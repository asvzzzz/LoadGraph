#ifndef IGCL_MIN_H
#define IGCL_MIN_H

// Minimal, hand-written declarations of the part of the Intel Graphics Control
// Library (IGCL) that src/lib_sensors/intel_monitor.cpp calls. Intel publishes
// the full interface in "igcl_api.h" (github.com/intel/drivers.gpu.control-
// library, ~9400 lines); only the dozen structures and eighteen entry points
// listed below are needed here, so no third-party source is added to the tree.
//
// Why the layout must be exact: every IGCL structure starts with Size and
// Version and is filled in by the driver, so a wrong field offset does not
// crash - it silently reports the wrong number. The sizes and offsets below
// were therefore not guessed: they were measured from Intel's own header with
// cl.exe (MSVC x64) and g++ (x64) and are pinned by the static_asserts at the
// end of this file. If a future IGCL revision changes a structure, the assert
// fires at compile time instead of corrupting a metric. The driver also
// validates the Size field we pass, so a mismatch is additionally reported at
// runtime as CTL_RESULT_ERROR_* (logged by the monitor).
//
// Naming follows Intel's interface on purpose: these names describe the ABI the
// DLL expects. The calling convention is __cdecl, like Intel's CTL_APICALL.
//
// Enum-typed fields are declared as 32 bit integers: both MSVC and gcc give an
// unscoped enum the size of int, which the static asserts confirm, and an
// integer field also accepts values Intel may add in a later revision without
// introducing undefined behaviour in our comparisons.

#include <cstddef>
#include <cstdint>
#include <cstring>

#ifdef _WIN32
#define IGCL_CALL __cdecl
#else
#define IGCL_CALL
#endif

// ---------------------------------------------------------------------------
// Version handshake
// ---------------------------------------------------------------------------

// IGCL interface version this module is written against.
#define IGCL_IMPL_MAJOR_VERSION 1
#define IGCL_IMPL_MINOR_VERSION 1
#define IGCL_MAKE_VERSION(major, minor) (((major) << 16) | ((minor) & 0x0000ffff))
#define IGCL_MAJOR_OF(ver) ((ver) >> 16)
#define IGCL_MINOR_OF(ver) ((ver) & 0x0000ffff)

// Sizes of the fixed arrays inside the adapter properties structure.
#define IGCL_MAX_DEVICE_NAME_LEN 100
#define IGCL_MAX_RESERVED_SIZE   108

// Return codes. Intel declares them as an enumeration, but the value travels as
// a 32 bit integer and a newer driver may return a code this list does not
// name, so the values are carried in an int32_t and the names below are plain
// enumerators used only as constants: storing a value outside the declared set
// into a small enum type would be undefined behaviour. The numeric values are
// part of the interface definition, not labels we invented.
typedef int32_t ctl_result_t;

enum
{
    CTL_RESULT_SUCCESS                        = 0x00000000,
    CTL_RESULT_ERROR_DEVICE_LOST              = 0x00000003,
    CTL_RESULT_ERROR_OUT_OF_HOST_MEMORY       = 0x00000004,
    CTL_RESULT_ERROR_OUT_OF_DEVICE_MEMORY     = 0x00000005,
    CTL_RESULT_ERROR_INSUFFICIENT_PERMISSIONS = 0x00000006,
    CTL_RESULT_ERROR_NOT_AVAILABLE            = 0x00000007,
    CTL_RESULT_ERROR_UNINITIALIZED            = 0x00000008,
    CTL_RESULT_ERROR_UNSUPPORTED_VERSION      = 0x00000009,
    CTL_RESULT_ERROR_UNSUPPORTED_FEATURE      = 0x0000000A,
    CTL_RESULT_ERROR_INVALID_ARGUMENT         = 0x0000000B,
    CTL_RESULT_ERROR_INVALID_API_HANDLE       = 0x0000000C,
    CTL_RESULT_ERROR_INVALID_NULL_HANDLE      = 0x0000000D,
    CTL_RESULT_ERROR_INVALID_NULL_POINTER     = 0x0000000E,
    CTL_RESULT_ERROR_INVALID_SIZE             = 0x0000000F,
    CTL_RESULT_ERROR_UNSUPPORTED_SIZE         = 0x00000010,
    CTL_RESULT_ERROR_LOAD                     = 0x00000026,
    CTL_RESULT_ERROR_DEVICE_UNAVAILABLE       = 0x00000027
};

static_assert(sizeof(ctl_result_t) == 4, "IGCL ABI: ctl_result_t is 32 bit");

// ---------------------------------------------------------------------------
// Opaque handles (Intel declares them as pointers to incomplete structs)
// ---------------------------------------------------------------------------

struct _ctl_api_handle_t;                 typedef struct _ctl_api_handle_t* ctl_api_handle_t;
struct _ctl_device_adapter_handle_t;      typedef struct _ctl_device_adapter_handle_t* ctl_device_adapter_handle_t;
struct _ctl_temp_handle_t;                typedef struct _ctl_temp_handle_t* ctl_temp_handle_t;
struct _ctl_freq_handle_t;                typedef struct _ctl_freq_handle_t* ctl_freq_handle_t;
struct _ctl_pwr_handle_t;                 typedef struct _ctl_pwr_handle_t* ctl_pwr_handle_t;
struct _ctl_fan_handle_t;                 typedef struct _ctl_fan_handle_t* ctl_fan_handle_t;
struct _ctl_engine_handle_t;              typedef struct _ctl_engine_handle_t* ctl_engine_handle_t;

// ---------------------------------------------------------------------------
// Constants of the enumerated properties we select between
// ---------------------------------------------------------------------------

enum
{
    CTL_DEVICE_TYPE_GRAPHICS = 1
};

enum
{
    CTL_ADAPTER_PROPERTIES_FLAG_INTEGRATED = 1 << 0
};

enum
{
    CTL_INIT_FLAG_USE_LEVEL_ZERO = 1 << 0
};

// Engine groups. GT covers all engines of the adapter, RENDER and MEDIA are
// subsets, so the utilization of a card is the maximum of the groups and not
// their sum.
enum
{
    CTL_ENGINE_GROUP_GT = 0,
    CTL_ENGINE_GROUP_RENDER = 1,
    CTL_ENGINE_GROUP_MEDIA = 2
};

enum
{
    CTL_TEMP_SENSORS_GLOBAL = 0,
    CTL_TEMP_SENSORS_GPU = 1,
    CTL_TEMP_SENSORS_MEMORY = 2
};

enum
{
    CTL_FAN_SPEED_UNITS_RPM = 0,
    CTL_FAN_SPEED_UNITS_PERCENT = 1
};

enum
{
    CTL_FREQ_DOMAIN_GPU = 0,
    CTL_FREQ_DOMAIN_MEMORY = 1,
    CTL_FREQ_DOMAIN_MEDIA = 2
};

// ---------------------------------------------------------------------------
// Structures (field order and sizes verified against Intel's header)
// ---------------------------------------------------------------------------

typedef uint32_t ctl_version_info_t;

typedef struct _ctl_application_id_t
{
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];

} ctl_application_id_t;

typedef struct _ctl_init_args_t
{
    uint32_t            Size;              // [in]  sizeof(ctl_init_args_t)
    uint8_t             Version;           // [in]  structure version, 0
    ctl_version_info_t  AppVersion;        // [in]  interface version the app uses
    uint32_t            flags;             // [in]  CTL_INIT_FLAG_* mask
    ctl_version_info_t  SupportedVersion;  // [out] interface version of the DLL
    ctl_application_id_t ApplicationUID;   // [in]  may stay zero

} ctl_init_args_t;

typedef struct _ctl_firmware_version_t
{
    uint64_t major_version;
    uint64_t minor_version;
    uint64_t build_number;

} ctl_firmware_version_t;

typedef struct _ctl_adapter_bdf_t
{
    uint8_t bus;
    uint8_t device;
    uint8_t function;

} ctl_adapter_bdf_t;

typedef struct _ctl_device_adapter_properties_t
{
    uint32_t Size;
    uint8_t  Version;
    void*    pDeviceID;
    uint32_t device_id_size;
    int32_t  device_type;                    // CTL_DEVICE_TYPE_*
    uint32_t supported_subfunction_flags;
    uint64_t driver_version;
    ctl_firmware_version_t firmware_version;
    uint32_t pci_vendor_id;
    uint32_t pci_device_id;
    uint32_t rev_id;
    uint32_t num_eus_per_sub_slice;
    uint32_t num_sub_slices_per_slice;
    uint32_t num_slices;
    char     name[IGCL_MAX_DEVICE_NAME_LEN];
    uint32_t graphics_adapter_properties;    // CTL_ADAPTER_PROPERTIES_FLAG_* mask
    uint32_t Frequency;
    uint16_t pci_subsys_id;
    uint16_t pci_subsys_vendor_id;
    ctl_adapter_bdf_t adapter_bdf;
    uint32_t num_xe_cores;
    char     reserved[IGCL_MAX_RESERVED_SIZE];

} ctl_device_adapter_properties_t;

typedef struct _ctl_engine_properties_t
{
    uint32_t Size;
    uint8_t  Version;
    int32_t  type;                           // CTL_ENGINE_GROUP_*

} ctl_engine_properties_t;

// Activity counters of one engine group. Both counters are microseconds, so
// the utilization is (s2.activeTime - s1.activeTime) /
// (s2.timestamp - s1.timestamp) - the formula Intel documents for this struct.
typedef struct _ctl_engine_stats_t
{
    uint32_t Size;
    uint8_t  Version;
    uint64_t activeTime;                     // microseconds of active work
    uint64_t timestamp;                      // microseconds, same base as above

} ctl_engine_stats_t;

typedef struct _ctl_temp_properties_t
{
    uint32_t Size;
    uint8_t  Version;
    int32_t  type;                           // CTL_TEMP_SENSORS_*
    double   maxTemperature;                 // degrees Celsius for this card

} ctl_temp_properties_t;

typedef struct _ctl_fan_properties_t
{
    uint32_t Size;
    uint8_t  Version;
    uint8_t  canControl;                     // bool
    uint32_t supportedModes;
    uint32_t supportedUnits;
    int32_t  maxRPM;                         // -1 when the card does not say
    int32_t  maxPoints;

} ctl_fan_properties_t;

typedef struct _ctl_power_properties_t
{
    uint32_t Size;
    uint8_t  Version;
    uint8_t  canControl;                     // bool
    int32_t  defaultLimit;                   // milliwatts, -1 = unknown
    int32_t  minLimit;                       // milliwatts
    int32_t  maxLimit;                       // milliwatts

} ctl_power_properties_t;

// Watts are (s2.energy - s1.energy) / (s2.timestamp - s1.timestamp): the
// counter is in microjoules and the timestamp in microseconds, so the ratio is
// already watts. There is no instantaneous power value in this API.
typedef struct _ctl_power_energy_counter_t
{
    uint32_t Size;
    uint8_t  Version;
    uint64_t energy;                         // microjoules
    uint64_t timestamp;                      // microseconds

} ctl_power_energy_counter_t;

typedef struct _ctl_freq_properties_t
{
    uint32_t Size;
    uint8_t  Version;
    int32_t  type;                           // CTL_FREQ_DOMAIN_*
    uint8_t  canControl;                     // bool
    double   min;                            // MHz
    double   max;                            // MHz

} ctl_freq_properties_t;

typedef struct _ctl_freq_state_t
{
    uint32_t Size;
    uint8_t  Version;
    double   currentVoltage;                 // Volts, negative = unknown
    double   request;                        // MHz
    double   tdp;                            // MHz
    double   efficient;                      // MHz
    double   actual;                         // MHz, the resolved frequency
    uint32_t throttleReasons;

} ctl_freq_state_t;

// ---------------------------------------------------------------------------
// Entry points resolved from ControlLib.dll at runtime
// ---------------------------------------------------------------------------

typedef ctl_result_t (IGCL_CALL *ctl_pfnInit_t)(
    ctl_init_args_t*, ctl_api_handle_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnClose_t)(
    ctl_api_handle_t);
typedef ctl_result_t (IGCL_CALL *ctl_pfnEnumerateDevices_t)(
    ctl_api_handle_t, uint32_t*, ctl_device_adapter_handle_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnGetDeviceProperties_t)(
    ctl_device_adapter_handle_t, ctl_device_adapter_properties_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnEnumEngineGroups_t)(
    ctl_device_adapter_handle_t, uint32_t*, ctl_engine_handle_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnEngineGetProperties_t)(
    ctl_engine_handle_t, ctl_engine_properties_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnEngineGetActivity_t)(
    ctl_engine_handle_t, ctl_engine_stats_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnEnumTemperatureSensors_t)(
    ctl_device_adapter_handle_t, uint32_t*, ctl_temp_handle_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnTemperatureGetProperties_t)(
    ctl_temp_handle_t, ctl_temp_properties_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnTemperatureGetState_t)(
    ctl_temp_handle_t, double*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnEnumFans_t)(
    ctl_device_adapter_handle_t, uint32_t*, ctl_fan_handle_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnFanGetProperties_t)(
    ctl_fan_handle_t, ctl_fan_properties_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnFanGetState_t)(
    ctl_fan_handle_t, int32_t, int32_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnEnumPowerDomains_t)(
    ctl_device_adapter_handle_t, uint32_t*, ctl_pwr_handle_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnPowerGetProperties_t)(
    ctl_pwr_handle_t, ctl_power_properties_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnPowerGetEnergyCounter_t)(
    ctl_pwr_handle_t, ctl_power_energy_counter_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnEnumFrequencyDomains_t)(
    ctl_device_adapter_handle_t, uint32_t*, ctl_freq_handle_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnFrequencyGetProperties_t)(
    ctl_freq_handle_t, ctl_freq_properties_t*);
typedef ctl_result_t (IGCL_CALL *ctl_pfnFrequencyGetState_t)(
    ctl_freq_handle_t, ctl_freq_state_t*);

// ---------------------------------------------------------------------------
// Layout guards (measured with cl.exe /Zc and g++ on x64 from Intel's header)
// ---------------------------------------------------------------------------

static_assert(sizeof(ctl_application_id_t) == 16, "IGCL ABI: ctl_application_id_t");
static_assert(alignof(ctl_application_id_t) == 4, "IGCL ABI: ctl_application_id_t alignment");

static_assert(sizeof(ctl_init_args_t) == 36, "IGCL ABI: ctl_init_args_t");
static_assert(offsetof(ctl_init_args_t, AppVersion) == 8, "IGCL ABI: AppVersion");
static_assert(offsetof(ctl_init_args_t, flags) == 12, "IGCL ABI: flags");
static_assert(offsetof(ctl_init_args_t, SupportedVersion) == 16, "IGCL ABI: SupportedVersion");
static_assert(offsetof(ctl_init_args_t, ApplicationUID) == 20, "IGCL ABI: ApplicationUID");

static_assert(sizeof(ctl_firmware_version_t) == 24, "IGCL ABI: ctl_firmware_version_t");
static_assert(sizeof(ctl_adapter_bdf_t) == 3, "IGCL ABI: ctl_adapter_bdf_t");

static_assert(sizeof(ctl_device_adapter_properties_t) == 320, "IGCL ABI: ctl_device_adapter_properties_t");
static_assert(offsetof(ctl_device_adapter_properties_t, pDeviceID) == 8, "IGCL ABI: pDeviceID");
static_assert(offsetof(ctl_device_adapter_properties_t, device_type) == 20, "IGCL ABI: device_type");
static_assert(offsetof(ctl_device_adapter_properties_t, supported_subfunction_flags) == 24, "IGCL ABI: supported_subfunction_flags");
static_assert(offsetof(ctl_device_adapter_properties_t, driver_version) == 32, "IGCL ABI: driver_version");
static_assert(offsetof(ctl_device_adapter_properties_t, firmware_version) == 40, "IGCL ABI: firmware_version");
static_assert(offsetof(ctl_device_adapter_properties_t, pci_vendor_id) == 64, "IGCL ABI: pci_vendor_id");
static_assert(offsetof(ctl_device_adapter_properties_t, pci_device_id) == 68, "IGCL ABI: pci_device_id");
static_assert(offsetof(ctl_device_adapter_properties_t, rev_id) == 72, "IGCL ABI: rev_id");
static_assert(offsetof(ctl_device_adapter_properties_t, num_eus_per_sub_slice) == 76, "IGCL ABI: num_eus_per_sub_slice");
static_assert(offsetof(ctl_device_adapter_properties_t, num_sub_slices_per_slice) == 80, "IGCL ABI: num_sub_slices_per_slice");
static_assert(offsetof(ctl_device_adapter_properties_t, num_slices) == 84, "IGCL ABI: num_slices");
static_assert(offsetof(ctl_device_adapter_properties_t, name) == 88, "IGCL ABI: name");
static_assert(offsetof(ctl_device_adapter_properties_t, graphics_adapter_properties) == 188, "IGCL ABI: graphics_adapter_properties");
static_assert(offsetof(ctl_device_adapter_properties_t, Frequency) == 192, "IGCL ABI: Frequency");
static_assert(offsetof(ctl_device_adapter_properties_t, pci_subsys_id) == 196, "IGCL ABI: pci_subsys_id");
static_assert(offsetof(ctl_device_adapter_properties_t, pci_subsys_vendor_id) == 198, "IGCL ABI: pci_subsys_vendor_id");
static_assert(offsetof(ctl_device_adapter_properties_t, adapter_bdf) == 200, "IGCL ABI: adapter_bdf");
static_assert(offsetof(ctl_device_adapter_properties_t, num_xe_cores) == 204, "IGCL ABI: num_xe_cores");
static_assert(offsetof(ctl_device_adapter_properties_t, reserved) == 208, "IGCL ABI: reserved");

static_assert(sizeof(ctl_engine_properties_t) == 12, "IGCL ABI: ctl_engine_properties_t");
static_assert(offsetof(ctl_engine_properties_t, type) == 8, "IGCL ABI: engine type");

static_assert(sizeof(ctl_engine_stats_t) == 24, "IGCL ABI: ctl_engine_stats_t");
static_assert(offsetof(ctl_engine_stats_t, activeTime) == 8, "IGCL ABI: activeTime");
static_assert(offsetof(ctl_engine_stats_t, timestamp) == 16, "IGCL ABI: engine timestamp");

static_assert(sizeof(ctl_temp_properties_t) == 24, "IGCL ABI: ctl_temp_properties_t");
static_assert(offsetof(ctl_temp_properties_t, type) == 8, "IGCL ABI: temp type");
static_assert(offsetof(ctl_temp_properties_t, maxTemperature) == 16, "IGCL ABI: maxTemperature");

static_assert(sizeof(ctl_fan_properties_t) == 24, "IGCL ABI: ctl_fan_properties_t");
static_assert(offsetof(ctl_fan_properties_t, canControl) == 5, "IGCL ABI: fan canControl");
static_assert(offsetof(ctl_fan_properties_t, supportedModes) == 8, "IGCL ABI: supportedModes");
static_assert(offsetof(ctl_fan_properties_t, supportedUnits) == 12, "IGCL ABI: supportedUnits");
static_assert(offsetof(ctl_fan_properties_t, maxRPM) == 16, "IGCL ABI: maxRPM");
static_assert(offsetof(ctl_fan_properties_t, maxPoints) == 20, "IGCL ABI: maxPoints");

static_assert(sizeof(ctl_power_properties_t) == 20, "IGCL ABI: ctl_power_properties_t");
static_assert(offsetof(ctl_power_properties_t, canControl) == 5, "IGCL ABI: power canControl");
static_assert(offsetof(ctl_power_properties_t, defaultLimit) == 8, "IGCL ABI: defaultLimit");
static_assert(offsetof(ctl_power_properties_t, minLimit) == 12, "IGCL ABI: minLimit");
static_assert(offsetof(ctl_power_properties_t, maxLimit) == 16, "IGCL ABI: maxLimit");

static_assert(sizeof(ctl_power_energy_counter_t) == 24, "IGCL ABI: ctl_power_energy_counter_t");
static_assert(offsetof(ctl_power_energy_counter_t, energy) == 8, "IGCL ABI: energy");
static_assert(offsetof(ctl_power_energy_counter_t, timestamp) == 16, "IGCL ABI: energy timestamp");

static_assert(sizeof(ctl_freq_properties_t) == 32, "IGCL ABI: ctl_freq_properties_t");
static_assert(offsetof(ctl_freq_properties_t, type) == 8, "IGCL ABI: freq type");
static_assert(offsetof(ctl_freq_properties_t, canControl) == 12, "IGCL ABI: freq canControl");
static_assert(offsetof(ctl_freq_properties_t, min) == 16, "IGCL ABI: freq min");
static_assert(offsetof(ctl_freq_properties_t, max) == 24, "IGCL ABI: freq max");

static_assert(sizeof(ctl_freq_state_t) == 56, "IGCL ABI: ctl_freq_state_t");
static_assert(offsetof(ctl_freq_state_t, currentVoltage) == 8, "IGCL ABI: currentVoltage");
static_assert(offsetof(ctl_freq_state_t, request) == 16, "IGCL ABI: freq request");
static_assert(offsetof(ctl_freq_state_t, tdp) == 24, "IGCL ABI: freq tdp");
static_assert(offsetof(ctl_freq_state_t, efficient) == 32, "IGCL ABI: freq efficient");
static_assert(offsetof(ctl_freq_state_t, actual) == 40, "IGCL ABI: freq actual");
static_assert(offsetof(ctl_freq_state_t, throttleReasons) == 48, "IGCL ABI: throttleReasons");

// ---------------------------------------------------------------------------
// ABI self-check helpers
//
// IGCL fills the structure the caller passes. If the driver's own layout is
// larger than the one declared above, it writes past our object - that does not
// crash, it silently reports the wrong number. A probe therefore places a
// sentinel-filled area directly behind the structure and inspects it after the
// call: a changed sentinel byte means the driver's layout differs from ours.
// ---------------------------------------------------------------------------

template <typename Struct>
struct IgclProbe
{
    Struct  value;
    uint8_t slack[64];
};

/// Fill everything with the sentinel, then restore the two input fields an
/// ordinary call would carry, so the probe looks like a normal call to the
/// driver.
template <typename Struct>
inline void PrepareIgclProbe(IgclProbe<Struct>& probe)
{
    memset(&probe, 0xAB, sizeof(probe));
    probe.value.Size    = sizeof(Struct);
    probe.value.Version = 0;
}

/// True when the driver touched the area behind our structure.
template <typename Struct>
inline bool IgclProbeWrittenPast(const IgclProbe<Struct>& probe)
{
    for (size_t i = 0; i < sizeof(probe.slack); ++i)
    {
        if (probe.slack[i] != 0xAB)
            return true;
    }
    return false;
}

#endif // IGCL_MIN_H
