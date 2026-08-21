#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <lowlevelmonitorconfigurationapi.h>
#include <physicalmonitorenumerationapi.h>
#include <powrprof.h>

#include <stdatomic.h>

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

    // Protected by debounce_lock. While active, only the latest trailing value is retained.
    atomic_int percent;
} MONITOR_CONTEXT;

static MONITOR_CONTEXT s_monitor_context = {
    .percent = -1,
};

ULONG callback(PVOID context, ULONG type, PVOID setting);
static void apply_brightness(ULONG percent);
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
    const DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS params = {
        .Callback = callback,
    };
    HPOWERNOTIFY notify;
    DWORD error = PowerSettingRegisterNotification(&GUID_DEVICE_POWER_POLICY_VIDEO_BRIGHTNESS, DEVICE_NOTIFY_CALLBACK, (HANDLE)&params, &notify);
    if (error != ERROR_SUCCESS) {
        return error;
    }

    for (int percent = -1;;) {
        for (;;) {
            int p = atomic_load_explicit(&s_monitor_context.percent, memory_order_relaxed);
            if (p != percent) {
                percent = p;
                break;
            }
            WaitOnAddress((void*)&s_monitor_context.percent, &p, sizeof(p), INFINITE);
        }
        apply_brightness(percent);
    }

    return 0;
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
    ULONG percent;
    memcpy(&percent, &((PPOWERBROADCAST_SETTING)setting)->Data, sizeof(percent));
    DEBUG_PRINT(L"Policy brightness -> %u%%\n", percent);
    atomic_store_explicit(&s_monitor_context.percent, percent, memory_order_relaxed);
    WakeByAddressAll((void*)&s_monitor_context.percent);
    return 0;
}

static void apply_brightness(ULONG percent)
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
    if (topology_hash != s_monitor_context.topology_hash || monitor_count != s_monitor_context.monitor_count) {
        MONITOR_CACHE* cache = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, monitor_count * sizeof(*cache));
        if (cache == NULL) {
            goto cleanup;
        }
        if (s_monitor_context.monitors != NULL) {
            HeapFree(GetProcessHeap(), 0, s_monitor_context.monitors);
        }
        s_monitor_context.topology_hash = topology_hash;
        s_monitor_context.monitors = cache;
        s_monitor_context.monitor_count = monitor_count;
    }

    for (DWORD index = 0; index < monitor_count; ++index) {
        MONITOR_CACHE* cache = &s_monitor_context.monitors[index];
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
