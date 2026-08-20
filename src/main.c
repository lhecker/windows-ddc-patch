#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <lowlevelmonitorconfigurationapi.h>
#include <physicalmonitorenumerationapi.h>
#include <powrprof.h>

#ifndef NDEBUG
#include <stdio.h>
#define DEBUG_PRINT(...) wprintf(__VA_ARGS__)
#else
#define DEBUG_PRINT(...) ((void)0)
#endif

typedef struct MONITOR_CACHE {
    // Last values confirmed by a successful DDC transaction.
    DWORD current;
    DWORD maximum;
    BOOL valid;
} MONITOR_CACHE;

typedef struct MONITOR_CONTEXT {
    // Topology and VCP state are accessed only by brightness_worker.
    ULONGLONG topology_hash;
    MONITOR_CACHE* monitors;
    DWORD monitor_count;

    // Reused for every leading-edge submission.
    PTP_WORK work;

    // Protected by debounce_lock. While active, only the latest trailing value is retained.
    ULONG leading_percent;
    ULONG trailing_percent;
    BOOL work_active;
    BOOL trailing_pending;
    SRWLOCK debounce_lock;
} MONITOR_CONTEXT;

static MONITOR_CONTEXT monitor_context = {
    .debounce_lock = SRWLOCK_INIT,
};

ULONG callback(PVOID context, ULONG type, PVOID setting);
static VOID CALLBACK brightness_worker(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WORK work);
static void apply_brightness(MONITOR_CONTEXT* monitor_context, ULONG percent);
static void hash_append_wstr(ULONGLONG* hash, LPCWCH str);
static ULONGLONG hash_monitor_topology(const DISPLAY_DEVICEW* display_device, const PHYSICAL_MONITOR* monitors, DWORD monitor_count);
static BOOL is_transient_ddc_error(DWORD error);
static BOOL get_brightness(HANDLE monitor, DWORD* current, DWORD* maximum);
static BOOL set_brightness(HANDLE monitor, DWORD brightness);

#ifdef NDEBUG
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous_instance, PWSTR command_line, int show_command)
#else
int main(int argc, wchar_t* argv[])
#endif
{
    monitor_context.work = CreateThreadpoolWork(brightness_worker, &monitor_context, NULL);
    if (monitor_context.work == NULL) {
        return GetLastError();
    }

    const DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS params = {
        .Callback = callback,
        .Context = &monitor_context,
    };
    HPOWERNOTIFY notify;
    DWORD error = PowerSettingRegisterNotification(&GUID_DEVICE_POWER_POLICY_VIDEO_BRIGHTNESS, DEVICE_NOTIFY_CALLBACK, (HANDLE)&params, &notify);
    if (error != ERROR_SUCCESS) {
        CloseThreadpoolWork(monitor_context.work);
        return error;
    }
    TerminateThread(GetCurrentThread(), 0);
}

static BOOL is_transient_ddc_error(DWORD error)
{
    return error == ERROR_GRAPHICS_DDCCI_INVALID_MESSAGE_COMMAND ||
           error == ERROR_GRAPHICS_DDCCI_INVALID_MESSAGE_LENGTH ||
           error == ERROR_GRAPHICS_DDCCI_INVALID_MESSAGE_CHECKSUM ||
           error == ERROR_GRAPHICS_I2C_ERROR_TRANSMITTING_DATA;
}

static BOOL get_brightness(HANDLE monitor, DWORD* current, DWORD* maximum)
{
    for (DWORD attempt = 0; attempt < 2; ++attempt) {
        MC_VCP_CODE_TYPE code_type;
        if (GetVCPFeatureAndVCPFeatureReply(monitor, 0x10, &code_type, current, maximum)) {
            return TRUE;
        }

        DWORD error = GetLastError();
        if (!is_transient_ddc_error(error) || attempt != 0) {
            SetLastError(error);
            return FALSE;
        }
    }
    return FALSE;
}

static BOOL set_brightness(HANDLE monitor, DWORD brightness)
{
    for (DWORD attempt = 0; attempt < 2; ++attempt) {
        if (SetVCPFeature(monitor, 0x10, brightness)) {
            return TRUE;
        }

        DWORD error = GetLastError();
        if (!is_transient_ddc_error(error) || attempt != 0) {
            SetLastError(error);
            return FALSE;
        }
    }
    return FALSE;
}

#define HASH_INIT 14695981039346656037ULL
#define HASH_PRIME 1099511628211ULL

static void hash_append_wstr(ULONGLONG* hash, LPCWCH str)
{
    do {
        *hash ^= *str;
        *hash *= HASH_PRIME;
    } while (*str++ != L'\0');
}

static ULONGLONG hash_monitor_topology(const DISPLAY_DEVICEW* display_device, const PHYSICAL_MONITOR* monitors, DWORD monitor_count)
{
    ULONGLONG hash = HASH_INIT;
    hash_append_wstr(&hash, display_device->DeviceID);
    for (DWORD index = 0; index < monitor_count; ++index) {
        hash_append_wstr(&hash, monitors[index].szPhysicalMonitorDescription);
    }
    return hash;
}

ULONG callback(PVOID context, ULONG type, PVOID setting)
{
    MONITOR_CONTEXT* monitor_context = context;
    ULONG percent;
    memcpy(&percent, &((PPOWERBROADCAST_SETTING)setting)->Data, sizeof(percent));

    DEBUG_PRINT(L"Policy brightness -> %u%%\n", percent);

    BOOL submit = FALSE;
    AcquireSRWLockExclusive(&monitor_context->debounce_lock);
    if (monitor_context->work_active) {
        monitor_context->trailing_percent = percent;
        monitor_context->trailing_pending = TRUE;
    } else {
        monitor_context->leading_percent = percent;
        monitor_context->work_active = TRUE;
        submit = TRUE;
    }
    ReleaseSRWLockExclusive(&monitor_context->debounce_lock);

    if (submit) {
        SubmitThreadpoolWork(monitor_context->work);
    }
    return 0;
}

static VOID CALLBACK brightness_worker(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WORK work)
{
    MONITOR_CONTEXT* monitor_context = context;
    ULONG percent;

    AcquireSRWLockExclusive(&monitor_context->debounce_lock);
    percent = monitor_context->leading_percent;
    ReleaseSRWLockExclusive(&monitor_context->debounce_lock);

    for (;;) {
        apply_brightness(monitor_context, percent);

        AcquireSRWLockExclusive(&monitor_context->debounce_lock);
        if (!monitor_context->trailing_pending) {
            monitor_context->work_active = FALSE;
            ReleaseSRWLockExclusive(&monitor_context->debounce_lock);
            return;
        }
        percent = monitor_context->trailing_percent;
        monitor_context->trailing_pending = FALSE;
        ReleaseSRWLockExclusive(&monitor_context->debounce_lock);
    }
}

static void apply_brightness(MONITOR_CONTEXT* monitor_context, ULONG percent)
{
    PHYSICAL_MONITOR* monitors = NULL;
    DWORD monitor_count = 0;
    BOOL monitors_acquired = FALSE;

    HMONITOR primary = MonitorFromPoint((POINT){0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW monitor_info = {
        .cbSize = sizeof(monitor_info),
    };
    if (!GetMonitorInfoW(primary, (MONITORINFO*)&monitor_info)) {
        DEBUG_PRINT(L"GetMonitorInfoW failed: %u\n", GetLastError());
        goto cleanup;
    }

    DISPLAY_DEVICEW display_device = {
        .cb = sizeof(display_device),
    };
    if (!EnumDisplayDevicesW(monitor_info.szDevice, 0, &display_device, EDD_GET_DEVICE_INTERFACE_NAME)) {
        DEBUG_PRINT(L"EnumDisplayDevicesW failed: %u\n", GetLastError());
        goto cleanup;
    }

    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(primary, &monitor_count) || monitor_count == 0) {
        DEBUG_PRINT(L"GetNumberOfPhysicalMonitorsFromHMONITOR failed: %u\n", GetLastError());
        goto cleanup;
    }

    monitors = HeapAlloc(GetProcessHeap(), 0, monitor_count * sizeof(*monitors));
    if (monitors == NULL) {
        goto cleanup;
    }
    if (!GetPhysicalMonitorsFromHMONITOR(primary, monitor_count, monitors)) {
        DEBUG_PRINT(L"GetPhysicalMonitorsFromHMONITOR failed: %u\n", GetLastError());
        goto cleanup;
    }
    monitors_acquired = TRUE;

    ULONGLONG topology_hash = hash_monitor_topology(&display_device, monitors, monitor_count);
    if (topology_hash != monitor_context->topology_hash || monitor_count != monitor_context->monitor_count) {
        MONITOR_CACHE* cache = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, monitor_count * sizeof(*cache));
        if (cache == NULL) {
            goto cleanup;
        }
        if (monitor_context->monitors != NULL) {
            HeapFree(GetProcessHeap(), 0, monitor_context->monitors);
        }
        monitor_context->topology_hash = topology_hash;
        monitor_context->monitors = cache;
        monitor_context->monitor_count = monitor_count;
    }

    for (DWORD index = 0; index < monitor_count; ++index) {
        MONITOR_CACHE* cache = &monitor_context->monitors[index];
        HANDLE monitor = monitors[index].hPhysicalMonitor;
        if (!cache->valid) {
            if (!get_brightness(monitor, &cache->current, &cache->maximum)) {
                DEBUG_PRINT(L"GetVCPFeatureAndVCPFeatureReply failed for %s: %u\n", monitors[index].szPhysicalMonitorDescription, GetLastError());
                continue;
            }
            cache->valid = TRUE;
        }

        DWORD brightness = (DWORD)((percent * (ULONGLONG)cache->maximum + 50) / 100);
        if (brightness != cache->current) {
            if (!set_brightness(monitor, brightness)) {
                DEBUG_PRINT(L"SetVCPFeature failed for %s: %u\n", monitors[index].szPhysicalMonitorDescription, GetLastError());
            } else {
                cache->current = brightness;
            }
        }
    }

cleanup:
    if (monitors_acquired) {
        DestroyPhysicalMonitors(monitor_count, monitors);
    }
    if (monitors != NULL) {
        HeapFree(GetProcessHeap(), 0, monitors);
    }
}
