// mock_ovms.hpp — Stubs for OVMS framework types enabling native laptop builds.
// Included via -include flag so it loads before any vehicle module header.

#pragma once

#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
#define ESP_LOGE(tag, fmt, ...) fprintf(stderr, "[E][%s] " fmt "\n", tag, ##__VA_ARGS__)
extern int g_log_warnings;  // ESP_LOGW calls so far (tests reset and check it)
#define ESP_LOGW(tag, fmt, ...) (g_log_warnings++, fprintf(stderr, "[W][%s] " fmt "\n", tag, ##__VA_ARGS__))
#define ESP_LOGI(tag, fmt, ...) fprintf(stdout, "[I][%s] " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) do {} while(0)
#define ESP_LOGV(tag, fmt, ...) do {} while(0)

// ---------------------------------------------------------------------------
// FreeRTOS stubs (only the bits used in vehicle_vwegolf.cpp)
// ---------------------------------------------------------------------------
typedef uint32_t TickType_t;
// Optional test hook run on every vTaskDelay, e.g. to let the "car" answer while `wakeup` waits.
extern std::function<void(TickType_t)> g_delay_hook;
inline void vTaskDelay(TickType_t t) { if (g_delay_hook) g_delay_hook(t); }
inline TickType_t pdMS_TO_TICKS(uint32_t ms) { return ms; }
extern uint32_t g_tick_count;
inline TickType_t xTaskGetTickCount() { return g_tick_count; }
static constexpr uint32_t portTICK_PERIOD_MS = 1;

// ---------------------------------------------------------------------------
// CAN types
// ---------------------------------------------------------------------------
typedef enum { CAN_frame_std, CAN_frame_ext } CAN_frame_format_t;
typedef enum { CAN_MODE_LISTEN, CAN_MODE_ACTIVE, CAN_MODE_OFF } CAN_mode_t;
typedef enum { CAN_SPEED_100KBPS = 100, CAN_SPEED_500KBPS = 500 } CAN_speed_t;
typedef enum {
    CAN_errorstate_none = 0,
    CAN_errorstate_active,
    CAN_errorstate_warning,
    CAN_errorstate_passive,
    CAN_errorstate_busoff,
} CAN_errorstate_t;

typedef union {
    struct { CAN_frame_format_t FF; uint8_t DLC; } B;
} CAN_FIR_t;

typedef int esp_err_t;
static constexpr esp_err_t ESP_OK     =  0;
static constexpr esp_err_t ESP_FAIL   = -1;
static constexpr esp_err_t ESP_QUEUED =  1;  // frame queued for later TX (matches can.h)

// One transmitted frame, recorded so the clima tests can assert exactly what the
// module put on the bus. The real canbus discards frames after TX; the mock keeps
// an ordered log (std vs ext, ID, DLC, payload).
struct TxRecord {
    bool     extended = false;
    uint32_t id       = 0;
    uint8_t  len      = 0;
    uint8_t  data[8]  = {};
};

struct canbus {
    uint8_t               m_busnumber = 0;
    std::vector<TxRecord> tx_log;
    CAN_errorstate_t      error_state = CAN_errorstate_none;
    // When set, WriteStandard/WriteExtended still log the frame but return ESP_FAIL, so
    // tests can exercise the TX-failure path (climate handshake bail / tx_fail notify).
    bool                  fail_tx = false;

    esp_err_t WriteStandard(uint32_t id, uint8_t len, uint8_t* data, int /*wait*/ = 0) {
        return LogTx(false, id, len, data);
    }
    esp_err_t WriteExtended(uint32_t id, uint8_t len, uint8_t* data, int /*wait*/ = 0) {
        return LogTx(true, id, len, data);
    }
    CAN_errorstate_t GetErrorState() { return error_state; }
    // Reset() result and call count, so tests can exercise a failed controller restart.
    esp_err_t reset_result = ESP_OK;
    int       reset_count  = 0;
    esp_err_t Reset() { reset_count++; return reset_result; }

    // Start / Stop / ClearStatus as the OBD code (can1) uses them; counted for the tests.
    CAN_mode_t m_mode = CAN_MODE_OFF;
    struct { uint32_t error_flags = 0; uint16_t errors_rx = 0; uint16_t errors_tx = 0; } m_status;
    esp_err_t start_result = ESP_OK;
    int start_count = 0, stop_count = 0, clear_count = 0;
    esp_err_t Start(CAN_mode_t mode, CAN_speed_t) {
        start_count++;
        m_mode = mode;  // like esp32can: set before the controller init, kept when that fails
        return start_result;
    }
    esp_err_t Stop() { stop_count++; m_mode = CAN_MODE_OFF; return ESP_OK; }
    void ClearStatus() { clear_count++; m_status = {}; error_state = CAN_errorstate_none; }

 private:
    esp_err_t LogTx(bool ext, uint32_t id, uint8_t len, uint8_t* data) {
        TxRecord r;
        r.extended = ext;
        r.id       = id;
        r.len      = len;
        for (uint8_t i = 0; i < len && i < 8; i++) r.data[i] = data[i];
        tx_log.push_back(r);
        return fail_tx ? ESP_FAIL : ESP_OK;
    }
};

// Device lookup (real: pcpapp MyPcpApp in pcp.h). Tests put their can1 object here.
struct dbcfile;
struct pcpapp {
    std::map<std::string, canbus*> devices;
    canbus* FindDeviceByName(const char* name) {
        auto it = devices.find(name);
        return it == devices.end() ? nullptr : it->second;
    }
};
extern pcpapp MyPcpApp;

// Real: main/ovms_mutex.h. No threads in the tests: does nothing.
struct OvmsMutex {};
struct OvmsMutexLock {
    explicit OvmsMutexLock(OvmsMutex*) {}
    ~OvmsMutexLock() {}
};

// Real: main/ovms_utils.h.
template<typename T> T Atomic_Get(volatile const T& variable) { return __atomic_load_n(&variable, __ATOMIC_SEQ_CST); }
template<typename T> T Atomic_Swap(volatile T& variable, T newVal) {
    return __atomic_exchange_n(&variable, newVal, __ATOMIC_SEQ_CST);
}
// Optional test hook run once before the next Atomic_SwapIf, e.g. to let another task get there first.
extern std::function<void()> g_swap_hook;
template<typename T> bool Atomic_SwapIf(volatile T& variable, T checkval, T newVal) {
    auto hook = g_swap_hook;
    g_swap_hook = nullptr;
    if (hook) hook();
    return __atomic_compare_exchange_n(&variable, &checkval, newVal, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

// Minimal user-notification stub (real OVMS: MyNotify.NotifyString). Records the last
// notification so the climate tests can assert the failure notification fires.
struct OvmsNotify {
    int         count = 0;
    std::string last_type, last_subtype, last_value;
    void NotifyString(const char* type, const char* subtype, const char* value) {
        count++;
        last_type    = type ? type : "";
        last_subtype = subtype ? subtype : "";
        last_value   = value ? value : "";
    }
};
extern OvmsNotify MyNotify;

// Event system stub (real OVMS: MyEvents, ovms_events.h). Keeps the registered callbacks so a test can
// signal an event and check the handler ran. SignalEvent runs them at once (the real one queues them
// for the events task) and returns how many ran.
typedef std::function<void(std::string, void*)> EventCallback;
struct OvmsEvents {
    struct Entry { std::string caller, event; EventCallback cb; };
    std::vector<Entry> entries;
    bool in_events_task = false;  // set by a test that plays the events task
    bool IsEventsTask() { return in_events_task; }
    void RegisterEvent(std::string caller, std::string event, EventCallback cb) {
        entries.push_back({caller, event, cb});
    }
    void DeregisterEvent(std::string caller) {
        std::vector<Entry> keep;
        for (auto& e : entries) if (e.caller != caller) keep.push_back(e);
        entries.swap(keep);
    }
    int SignalEvent(const std::string& event, void* data = nullptr) {
        int n = 0;
        auto copy = entries;  // a callback may (de)register
        for (auto& e : copy) if (e.event == event) { e.cb(event, data); n++; }
        return n;
    }
};
extern OvmsEvents MyEvents;

// Unit tags used in some metric SetValue calls (real code passes metric_unit_t; ignored here, except Miles)
static constexpr int Kilometers = 0;
static constexpr int Miles      = 1;  // converted to km
static constexpr int Minutes = 0;
static constexpr int Amps    = 0;
static constexpr int Celcius = 0;  // OVMS spells it 'Celcius'
static constexpr int Percentage = 0;
static constexpr int AmpHours = 0;
static constexpr int Volts = 0;
static constexpr int kW = 0;
static constexpr int Hours = 0;
static constexpr int Days = 0;
static constexpr int kWhP100K = 0;
static constexpr int Other = 0;
using metric_unit_t = int;

struct CAN_frame_t {
    canbus*    origin   = nullptr;
    void*      callback = nullptr;
    CAN_FIR_t  FIR      = {};
    uint32_t   MsgID    = 0;
    union {
        uint8_t  u8[8];
        uint32_t u32[2];
        uint64_t u64;
    } data = {};
};

// ---------------------------------------------------------------------------
// Metrics — store values in a global map keyed by metric name.
// The real code accesses metrics via pointer (->), so each StandardMetrics
// member is a pointer to an OvmsMetric.
// ---------------------------------------------------------------------------
struct MetricStore {
    std::map<std::string, double>      numbers;
    std::map<std::string, std::string> strings;
    // Per-metric SetValue call count. Used by the replay test to catch
    // "set once at boot, never updated again" regressions like the stuck
    // range_est bug — a static-value check passes but the metric isn't live.
    std::map<std::string, int>         writes;
    std::map<std::string, std::vector<double>> vectors;  // vector metrics (e.g. per-cell values)
    std::map<std::string, int>         order;  // number of the last write, to check the order of writes
    int                                last_write = 0;
    std::map<std::string, uint32_t>    written_ms;  // g_tick_count at the last write
    void wrote(const std::string& n) { writes[n]++; order[n] = ++last_write; written_ms[n] = g_tick_count; }
    void reset() {
        numbers.clear(); strings.clear(); writes.clear(); vectors.clear(); order.clear();
        written_ms.clear();
    }
    int  write_count(const std::string& n) const {
        auto it = writes.find(n);
        return it == writes.end() ? 0 : it->second;
    }
};
extern MetricStore g_metrics;

// Every metric object by name (real: MyMetrics.Find()). Metric objects live for the whole test run.
inline std::map<std::string, void*>& mock_metric_registry() {
    static std::map<std::string, void*> registry;
    return registry;
}

// Optional test hook run on every numeric SetValue, with the metric's name.
extern std::function<void(const std::string&)> g_metric_hook;

template<typename T>
struct OvmsMetric {
    std::string name;
    explicit OvmsMetric(const char* n) : name(n) { mock_metric_registry()[name] = this; }
    // Real: (name, autostale, units, persist); a metric made this way stays undefined until set.
    OvmsMetric(const char* n, int /*autostale*/, int /*units*/ = 0, bool /*persist*/ = false) : OvmsMetric(n) {}
    bool IsDefined() const          { return g_metrics.numbers.count(name) != 0; }
    void SetValue(T v)              {
        g_metrics.numbers[name] = static_cast<double>(v);
        g_metrics.wrote(name);
        if (auto hook = g_metric_hook) hook(name);
    }
    void SetValue(T v, int unit)    { SetValue(unit == Miles ? static_cast<T>(v * 1.609347) : v); }
    void Clear()                    { g_metrics.numbers.erase(name); }
    double Number() const {  // 0 while undefined; reading doesn't define it
        auto it = g_metrics.numbers.find(name);
        return it != g_metrics.numbers.end() ? it->second : 0;
    }
    T    AsValue() const  { return static_cast<T>(Number()); }
    int  AsInt() const    { return static_cast<int>(Number()); }
    float AsFloat() const { return static_cast<float>(Number()); }
};

template<>
struct OvmsMetric<std::string> {
    std::string name;
    explicit OvmsMetric(const char* n) : name(n) {}
    void        SetValue(const std::string& v) {
        g_metrics.strings[name] = v;
        g_metrics.wrote(name);
    }
    void        SetValue(const char* v)        {
        g_metrics.strings[name] = v ? v : "";
        g_metrics.wrote(name);
    }
    void        Clear() { g_metrics.strings.erase(name); }
    std::string AsValue()  const {
        auto it = g_metrics.strings.find(name);
        return it != g_metrics.strings.end() ? it->second : "";
    }
    std::string AsString() const { return AsValue(); }
    uint32_t    Age() const { return (g_tick_count - g_metrics.written_ms[name]) / 1000; }
};

template<>
struct OvmsMetric<bool> {
    std::string name;
    explicit OvmsMetric(const char* n) : name(n) {}
    void SetValue(bool v) {
        g_metrics.numbers[name] = v ? 1.0 : 0.0;
        g_metrics.wrote(name);
    }
    bool AsValue() const  { return g_metrics.numbers[name] != 0.0; }
    bool AsBool()  const  { return AsValue(); }
};

// Vector metric (subset): values kept in g_metrics.vectors.
template<typename T>
struct OvmsMetricVector {
    std::string name;
    explicit OvmsMetricVector(const char* n) : name(n) {}
    // Real: (name, autostale, units, persist); undefined until set. Found by MyMetrics.Find().
    OvmsMetricVector(const char* n, int /*autostale*/, int /*units*/ = 0, bool /*persist*/ = false) : name(n) {
        mock_metric_registry()[name] = this;
    }
    bool IsDefined() const { return g_metrics.vectors.count(name) != 0; }
    std::vector<T> AsVector() const {
        auto it = g_metrics.vectors.find(name);
        return it == g_metrics.vectors.end() ? std::vector<T>() : std::vector<T>(it->second.begin(), it->second.end());
    }
    void SetValue(const std::vector<T>& v) {
        g_metrics.vectors[name] = std::vector<double>(v.begin(), v.end());
        g_metrics.wrote(name);
    }
    void Clear() { g_metrics.vectors.erase(name); }
};

using OvmsMetricFloat  = OvmsMetric<float>;
using OvmsMetricInt    = OvmsMetric<int>;
using OvmsMetricInt64  = OvmsMetric<int64_t>;
using OvmsMetricBool   = OvmsMetric<bool>;
using OvmsMetricString = OvmsMetric<std::string>;

// StandardMetrics — members are POINTERS to match how the real code accesses them.
struct StandardMetricsType {
    // Battery
    OvmsMetricFloat*  ms_v_bat_soc             = new OvmsMetricFloat("ms_v_bat_soc");
    OvmsMetricFloat*  ms_v_bat_voltage          = new OvmsMetricFloat("ms_v_bat_voltage");
    OvmsMetricFloat*  ms_v_bat_current          = new OvmsMetricFloat("ms_v_bat_current");
    OvmsMetricFloat*  ms_v_bat_power            = new OvmsMetricFloat("ms_v_bat_power");
    OvmsMetricFloat*  ms_v_bat_temp             = new OvmsMetricFloat("ms_v_bat_temp");
    OvmsMetricFloat*  ms_v_bat_capacity         = new OvmsMetricFloat("ms_v_bat_capacity");
    OvmsMetricFloat*  ms_v_bat_soh              = new OvmsMetricFloat("ms_v_bat_soh");
    OvmsMetricFloat*  ms_v_bat_cac              = new OvmsMetricFloat("ms_v_bat_cac");
    OvmsMetricBool*   ms_v_bat_12v_voltage_alert = new OvmsMetricBool("ms_v_bat_12v_voltage_alert");
    OvmsMetricFloat*  ms_v_bat_range_est        = new OvmsMetricFloat("ms_v_bat_range_est");
    OvmsMetricFloat*  ms_v_bat_range_full       = new OvmsMetricFloat("ms_v_bat_range_full");
    OvmsMetricFloat*  ms_v_bat_range_ideal      = new OvmsMetricFloat("ms_v_bat_range_ideal");
    OvmsMetricFloat*  ms_v_bat_pack_vmin          = new OvmsMetricFloat("ms_v_bat_pack_vmin");
    OvmsMetricFloat*  ms_v_bat_pack_vmax          = new OvmsMetricFloat("ms_v_bat_pack_vmax");
    OvmsMetricFloat*  ms_v_bat_pack_tmin          = new OvmsMetricFloat("ms_v_bat_pack_tmin");
    OvmsMetricFloat*  ms_v_bat_pack_tmax          = new OvmsMetricFloat("ms_v_bat_pack_tmax");
    OvmsMetricFloat*  ms_v_bat_energy_used_total  = new OvmsMetricFloat("ms_v_bat_energy_used_total");
    OvmsMetricFloat*  ms_v_bat_energy_recd_total  = new OvmsMetricFloat("ms_v_bat_energy_recd_total");
    OvmsMetricFloat*  ms_v_bat_coulomb_used_total = new OvmsMetricFloat("ms_v_bat_coulomb_used_total");
    OvmsMetricFloat*  ms_v_bat_coulomb_recd_total = new OvmsMetricFloat("ms_v_bat_coulomb_recd_total");
    // Position / speed
    OvmsMetricFloat*  ms_v_pos_speed            = new OvmsMetricFloat("ms_v_pos_speed");
    OvmsMetricFloat*  ms_v_pos_odometer         = new OvmsMetricFloat("ms_v_pos_odometer");
    OvmsMetricFloat*  ms_v_pos_latitude         = new OvmsMetricFloat("ms_v_pos_latitude");
    OvmsMetricFloat*  ms_v_pos_longitude        = new OvmsMetricFloat("ms_v_pos_longitude");
    OvmsMetricBool*   ms_v_pos_gpslock          = new OvmsMetricBool("ms_v_pos_gpslock");
    OvmsMetricString* ms_v_pos_gpsmode          = new OvmsMetricString("ms_v_pos_gpsmode");
    OvmsMetricFloat*  ms_v_pos_gpshdop          = new OvmsMetricFloat("ms_v_pos_gpshdop");
    OvmsMetricInt*    ms_v_pos_satcount         = new OvmsMetricInt("ms_v_pos_satcount");
    OvmsMetricInt*    ms_v_pos_gpssq            = new OvmsMetricInt("ms_v_pos_gpssq");
    OvmsMetricInt64*  ms_v_pos_gpstime          = new OvmsMetricInt64("ms_v_pos_gpstime");
    OvmsMetricFloat*  ms_v_pos_direction        = new OvmsMetricFloat("ms_v_pos_direction");
    OvmsMetricFloat*  ms_v_pos_altitude         = new OvmsMetricFloat("ms_v_pos_altitude");
    // Environment / body
    OvmsMetricInt*    ms_v_env_gear             = new OvmsMetricInt("ms_v_env_gear");
    OvmsMetricInt*    ms_v_env_drivemode        = new OvmsMetricInt("ms_v_env_drivemode");
    OvmsMetricFloat*  ms_v_env_temp             = new OvmsMetricFloat("ms_v_env_temp");
    OvmsMetricBool*   ms_v_env_headlights       = new OvmsMetricBool("ms_v_env_headlights");
    OvmsMetricInt*    ms_v_env_cabinfan         = new OvmsMetricInt("ms_v_env_cabinfan");
    OvmsMetricString* ms_v_env_cabinintake      = new OvmsMetricString("ms_v_env_cabinintake");
    OvmsMetricString* ms_v_env_cabinvent        = new OvmsMetricString("ms_v_env_cabinvent");
    OvmsMetricInt*    ms_v_env_service_range    = new OvmsMetricInt("ms_v_env_service_range");
    OvmsMetricInt64*  ms_v_env_service_time     = new OvmsMetricInt64("ms_v_env_service_time");
    OvmsMetricFloat*  ms_v_env_cabintemp        = new OvmsMetricFloat("ms_v_env_cabintemp");
    OvmsMetricFloat*  ms_v_env_cabinsetpoint    = new OvmsMetricFloat("ms_v_env_cabinsetpoint");
    OvmsMetricBool*   ms_v_env_on               = new OvmsMetricBool("ms_v_env_on");
    OvmsMetricBool*   ms_v_env_awake            = new OvmsMetricBool("ms_v_env_awake");
    OvmsMetricBool*   ms_v_env_locked           = new OvmsMetricBool("ms_v_env_locked");
    OvmsMetricBool*   ms_v_env_alarm            = new OvmsMetricBool("ms_v_env_alarm");
    OvmsMetricBool*   ms_v_env_hvac             = new OvmsMetricBool("ms_v_env_hvac");
    OvmsMetricBool*   ms_v_env_heating          = new OvmsMetricBool("ms_v_env_heating");
    OvmsMetricBool*   ms_v_env_cooling          = new OvmsMetricBool("ms_v_env_cooling");
    OvmsMetricBool*   ms_v_env_charging12v      = new OvmsMetricBool("ms_v_env_charging12v");
    OvmsMetricBool*   ms_v_env_aux12v           = new OvmsMetricBool("ms_v_env_aux12v");
    OvmsMetricInt*    ms_v_env_parktime         = new OvmsMetricInt("ms_v_env_parktime");
    // Doors
    OvmsMetricBool*   ms_v_door_fl              = new OvmsMetricBool("ms_v_door_fl");
    OvmsMetricBool*   ms_v_door_fr              = new OvmsMetricBool("ms_v_door_fr");
    OvmsMetricBool*   ms_v_door_rl              = new OvmsMetricBool("ms_v_door_rl");
    OvmsMetricBool*   ms_v_door_rr              = new OvmsMetricBool("ms_v_door_rr");
    OvmsMetricBool*   ms_v_door_hood            = new OvmsMetricBool("ms_v_door_hood");
    OvmsMetricBool*   ms_v_door_trunk           = new OvmsMetricBool("ms_v_door_trunk");
    OvmsMetricBool*   ms_v_door_chargeport      = new OvmsMetricBool("ms_v_door_chargeport");
    // Charge
    OvmsMetricBool*   ms_v_charge_inprogress    = new OvmsMetricBool("ms_v_charge_inprogress");
    OvmsMetricString* ms_v_charge_state         = new OvmsMetricString("ms_v_charge_state");
    OvmsMetricString* ms_v_charge_substate      = new OvmsMetricString("ms_v_charge_substate");
    OvmsMetricString* ms_v_charge_type          = new OvmsMetricString("ms_v_charge_type");
    OvmsMetricBool*   ms_v_charge_timermode     = new OvmsMetricBool("ms_v_charge_timermode");
    OvmsMetricFloat*  ms_v_charge_climit        = new OvmsMetricFloat("ms_v_charge_climit");
    OvmsMetricInt*    ms_v_charge_duration_full = new OvmsMetricInt("ms_v_charge_duration_full");
    OvmsMetricFloat*  ms_v_charge_voltage       = new OvmsMetricFloat("ms_v_charge_voltage");
    OvmsMetricFloat*  ms_v_charge_current       = new OvmsMetricFloat("ms_v_charge_current");
    OvmsMetricFloat*  ms_v_charge_power         = new OvmsMetricFloat("ms_v_charge_power");
    OvmsMetricFloat*  ms_v_charge_efficiency    = new OvmsMetricFloat("ms_v_charge_efficiency");
    OvmsMetricFloat*  ms_v_charge_temp          = new OvmsMetricFloat("ms_v_charge_temp");
    OvmsMetricFloat*  ms_v_charge_kwh           = new OvmsMetricFloat("ms_v_charge_kwh");
    OvmsMetricFloat*  ms_v_charge_kwh_grid      = new OvmsMetricFloat("ms_v_charge_kwh_grid");
    OvmsMetricFloat*  ms_v_charge_kwh_grid_total = new OvmsMetricFloat("ms_v_charge_kwh_grid_total");
    OvmsMetricBool*   ms_v_charge_pilot         = new OvmsMetricBool("ms_v_charge_pilot");
    OvmsMetricFloat*  ms_v_charge_12v_voltage   = new OvmsMetricFloat("ms_v_charge_12v_voltage");
    OvmsMetricFloat*  ms_v_charge_12v_current   = new OvmsMetricFloat("ms_v_charge_12v_current");
    OvmsMetricFloat*  ms_v_charge_12v_power     = new OvmsMetricFloat("ms_v_charge_12v_power");
    // Identity
    OvmsMetricString* ms_v_vin                  = new OvmsMetricString("ms_v_vin");
    // Monotonic time
    OvmsMetricInt*    ms_m_monotonic            = new OvmsMetricInt("ms_m_monotonic");
};
extern StandardMetricsType StandardMetrics;
// The source uses both 'StandardMetrics' and 'StdMetrics' — make them the same object.
#define StdMetrics StandardMetrics

// ---------------------------------------------------------------------------
// Metric registry (subset) — InitInt creates a standalone custom metric.
// ---------------------------------------------------------------------------
static constexpr int SM_STALE_NONE = 0;
static constexpr int SM_STALE_MIN = 60;
static constexpr int SM_STALE_MID = 120;
static constexpr int SM_STALE_HIGH = 3600;
static constexpr int SM_STALE_MAX = 65535;
struct OvmsMetrics {
    // Real: any metric by name, nullptr if none. Here: numeric metrics made with the (name, ...) constructors.
    void* Find(const char* name) {
        auto it = mock_metric_registry().find(name);
        return it != mock_metric_registry().end() ? it->second : nullptr;
    }
    // Real: created undefined unless a value string is given.
    template<typename T>
    OvmsMetricVector<T>* InitVector(const char* name, int /*autostale*/ = 0, const char* /*value*/ = nullptr,
                                    int /*units*/ = 0, bool /*persist*/ = false) {
        static std::map<std::string, std::unique_ptr<OvmsMetricVector<T>>> registry;
        auto& slot = registry[name];
        if (!slot) slot.reset(new OvmsMetricVector<T>(name));
        return slot.get();
    }
    OvmsMetricInt* InitInt(const char* name, int /*autostale*/ = 0, int value = 0, int /*units*/ = 0) {
        // Real OVMS metrics are singletons by name owned by the framework for the process
        // lifetime; mirror that so repeated registrations return the same object and the harness
        // owns every allocation (no per-vehicle leak — the registry frees them at exit).
        static std::map<std::string, std::unique_ptr<OvmsMetricInt>> registry;
        auto& slot = registry[name];
        if (!slot) slot.reset(new OvmsMetricInt(name));
        slot->SetValue(value);
        return slot.get();
    }
    // InitFloat mirrors InitInt for float custom metrics (e.g. xvg.c.ac.p).
    OvmsMetricFloat* InitFloat(const char* name, int /*autostale*/ = 0, float value = 0, int /*units*/ = 0,
                               bool /*persist*/ = false) {
        static std::map<std::string, std::unique_ptr<OvmsMetricFloat>> registry;
        auto& slot = registry[name];
        if (!slot) slot.reset(new OvmsMetricFloat(name));
        slot->SetValue(value);
        return slot.get();
    }
    // InitBool mirrors InitInt for boolean custom metrics (e.g. xvg.v.env.heated_front_window).
    OvmsMetricBool* InitBool(const char* name, int /*autostale*/ = 0, bool value = false) {
        static std::map<std::string, std::unique_ptr<OvmsMetricBool>> registry;
        auto& slot = registry[name];
        if (!slot) slot.reset(new OvmsMetricBool(name));
        slot->SetValue(value);
        return slot.get();
    }
    // InitString mirrors the others for string custom metrics (e.g. xvg.v.env.climate.state).
    OvmsMetricString* InitString(const char* name, int /*autostale*/ = 0, const char* value = nullptr) {
        static std::map<std::string, std::unique_ptr<OvmsMetricString>> registry;
        auto& slot = registry[name];
        if (!slot) slot.reset(new OvmsMetricString(name));
        if (value) slot->SetValue(value);
        return slot.get();
    }
};
extern OvmsMetrics MyMetrics;

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------
struct OvmsConfig {
    // Backing store so tests can exercise config-driven paths (e.g. clima cc-temp).
    // Real OvmsConfig persists per param+instance; here a flat "param/instance" map.
    std::map<std::string, std::string> store;

    void RegisterParam(const char*, const char*, bool=true, bool=true) {}
    std::string GetParamValue(const char* param, const char* instance,
                              const char* def="") const {
        auto it = store.find(std::string(param) + "/" + instance);
        return it != store.end() ? it->second : def;
    }
    int GetParamValueInt(const char* param, const char* instance, int def=0) const {
        auto it = store.find(std::string(param) + "/" + instance);
        return it != store.end() ? atoi(it->second.c_str()) : def;
    }
    bool GetParamValueBool(const char* param, const char* instance, bool def=false) const {
        auto it = store.find(std::string(param) + "/" + instance);
        if (it == store.end() || it->second.empty()) return def;
        return it->second == "yes" || it->second == "true" || it->second == "1";
    }
    void SetParamValue(const std::string& param, const std::string& instance, const std::string& value) {
        store[param + "/" + instance] = value;
    }
    void DeleteInstance(const std::string& param, const std::string& instance) {
        store.erase(param + "/" + instance);
    }
};
extern OvmsConfig MyConfig;
// Real: one config instance ("xvg"), passed with config.changed.
struct OvmsConfigParam {
    std::string name;
    std::string GetName() const { return name; }
};

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
// Records what a command prints, so tests can check its output.
struct OvmsWriter {
    std::string out;
    int printf(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        out += buf;
        return n;
    }
    int puts(const char* s) { out += s; out += "\n"; return 0; }
};
struct OvmsCommand {
    OvmsCommand* RegisterCommand(const char*, const char*, ...) { return this; }
};
struct OvmsCommandApp {
    OvmsCommand root;
    OvmsCommand* RegisterCommand(const char*, const char*, ...) { return &root; }
    void UnregisterCommand(const char*) {}
};
extern OvmsCommandApp MyCommandApp;

// ---------------------------------------------------------------------------
// Vehicle factory
// ---------------------------------------------------------------------------
struct OvmsVehicleFactory {
    template<typename T>
    void RegisterVehicle(const char*, const char*) {}
};
extern OvmsVehicleFactory MyVehicleFactory;

// ---------------------------------------------------------------------------
// Poller (subset of vehicle_poller.h / vehicle_common.h)
// ---------------------------------------------------------------------------
#define VEHICLE_POLL_NSTATES        4
#define VEHICLE_POLL_TYPE_READDATA  0x22
#define ISOTP_STD                   0
struct OvmsPoller {
    // Same aggregate shape as the real (packed, union) struct, so poll lists initialize the same way.
    struct poll_pid_t {
        uint32_t txmoduleid;
        uint32_t rxmoduleid;
        uint16_t type;
        union {
            uint16_t pid;
            struct {
                uint16_t pid;
                uint8_t datalen;
                uint8_t data[6];
            } args;  // request with further payload, single frame
        };
        uint16_t polltime[VEHICLE_POLL_NSTATES];
        uint8_t  pollbus;
        uint8_t  protocol;
    };
    struct poll_job_t {
        uint16_t type = 0;
        uint16_t pid = 0;
        uint16_t mlframe = 0;   // frame number of a multi-frame reply
        uint16_t mlremain = 0;
    };
    // The poll state this bus poller really runs (real: set by the poller task from the queue).
    uint8_t m_state = 0;
    uint8_t PollState() const { return m_state; }

    // One-off requests (real: OvmsPoller::OnceOffPoll, queued with OvmsVehicle::PollRequest). The test plays the
    // poller: Succeed() / Fail() call the callbacks once, as the real one does when the reply or error arrives.
    typedef std::function<void(uint16_t type, uint32_t module_sent, uint32_t module_rec, uint16_t pid,
                               CAN_frame_format_t format, const std::string& data)> poll_success_func;
    typedef std::function<void(uint16_t type, uint32_t module_sent, uint32_t module_rec, uint16_t pid,
                               int errorcode)> poll_fail_func;
    struct PollSeriesEntry {
        virtual ~PollSeriesEntry() {}
    };
    struct OnceOffPoll : PollSeriesEntry {
        poll_success_func success;
        poll_fail_func fail;
        uint32_t txid, rxid;
        uint8_t type;
        uint16_t pid;
        uint8_t protocol;
        std::string request;  // payload after the first pid
        uint8_t pollbus, retry_fail;
        bool done = false;
        OnceOffPoll(poll_success_func s, poll_fail_func f, uint32_t tx, uint32_t rx, uint8_t polltype, uint16_t p,
                    uint8_t prot, const std::string& req, uint8_t bus = 0, uint8_t retries = 0)
            : success(s), fail(f), txid(tx), rxid(rx), type(polltype), pid(p), protocol(prot), request(req),
              pollbus(bus), retry_fail(retries) {}
        void Succeed(const std::string& data) {
            if (done) return;
            done = true;
            if (success) success(type, txid, rxid, pid, CAN_frame_std, data);
        }
        void Fail(int code) {
            if (done) return;
            done = true;
            if (fail) fail(type, txid, rxid, pid, code);
        }
    };
};
#define POLLSINGLE_OK          0
#define POLLSINGLE_TIMEOUT    -1
#define POLLSINGLE_TXFAILURE  -2
#define POLLSINGLE_NORESPONSE -3
#define POLL_LIST_END { 0, 0, 0x00, 0x00, { 0, 0, 0, 0 }, 0, 0 }
struct OvmsPollers {
    OvmsPoller poller;          // the can1 poller, once created
    bool created = false;
    int get_poller_count = 0;   // GetPoller(..., force = true) calls
    bool drop_state = false;    // simulate a full poll queue: PollSetState() changes get lost
    OvmsPoller* GetPoller(canbus*, bool force = false) {
        if (force) { created = true; get_poller_count++; }
        return created ? &poller : nullptr;
    }
    // Real: finds "canN", powers it on and starts it; returns the start result.
    enum class BusPoweroff { None, System, Vehicle };
    BusPoweroff can1_poweroff = BusPoweroff::Vehicle;
    esp_err_t RegisterCanBus(int busno, CAN_mode_t mode, CAN_speed_t speed, dbcfile*, BusPoweroff autoPower,
                             canbus*& bus, int, OvmsWriter*) {
        bus = (busno == 1) ? MyPcpApp.FindDeviceByName("can1") : nullptr;
        if (bus == nullptr) return ESP_FAIL;
        bus->m_busnumber = static_cast<uint8_t>(busno);
        can1_poweroff = autoPower;
        return bus->Start(mode, speed);
    }
};
extern OvmsPollers MyPollers;

// ---------------------------------------------------------------------------
// OvmsVehicle base class
// ---------------------------------------------------------------------------
enum vehicle_command_t { Success, Fail, NotImplemented };

struct OvmsVehicle {
    // Expose the enum in the OvmsVehicle scope to match OvmsVehicle::vehicle_command_t
    using vehicle_command_t = ::vehicle_command_t;

    canbus* m_can1 = nullptr;
    canbus* m_can2 = nullptr;
    canbus* m_can3 = nullptr;

    // Scheduled climate restart state of the real OvmsVehicle (protected there).
    bool m_climate_restart = false;
    int  m_climate_restart_ticker = 0;
    bool m_climate_retry = false;

    // Allocate a real canbus per registered bus so the command/wake/heartbeat paths
    // (which call m_canN->WriteStandard/WriteExtended/GetErrorState) have a live object
    // and the clima tests can read its tx_log. Decode-only tests never touch the bus, but
    // a null m_canN segfaults the moment any TX is attempted.
    // Like the real one, registering starts the bus in the given mode. (can1 is registered by the OBD code
    // through MyPollers.RegisterCanBus, from MyPcpApp.)
    void RegisterCanBus(int bus, CAN_mode_t mode, CAN_speed_t speed, dbcfile* = nullptr, bool = true) {
        canbus** slot = (bus == 1) ? &m_can1 : (bus == 2) ? &m_can2 : &m_can3;
        if (!*slot) {
            *slot = new canbus();
            (*slot)->m_busnumber = static_cast<uint8_t>(bus);
        }
        (*slot)->Start(mode, speed);
    }

    // Poller state: the real one stores it (without a bus) and queues it for the poll task (no frames sent).
    uint8_t m_poll_state = 0;
    int m_test_poll_state_sets = 0;
    void PollSetState(uint8_t state, canbus* bus = nullptr) {
        if (!bus) m_poll_state = state;
        m_test_poll_state_sets++;
        if (!MyPollers.drop_state) MyPollers.poller.m_state = state;
    }
    // Poll list: the real one installs it at once (synchronous); recorded for the tests.
    const OvmsPoller::poll_pid_t* m_test_poll_list = nullptr;
    int m_test_poll_list_sets = 0;
    void PollSetPidList(canbus*, const OvmsPoller::poll_pid_t* plist) {
        m_test_poll_list = plist;
        m_test_poll_list_sets++;
    }
    // One-off requests by name. Real: the poller removes a finished one itself; removing one that has no result
    // yet calls its fail callback with POLLSINGLE_TIMEOUT (OnceOffPoll::Removing).
    std::map<std::string, std::shared_ptr<OvmsPoller::PollSeriesEntry>> m_test_poll_requests;
    int m_test_poll_request_count = 0;
    std::map<std::string, int> m_test_poll_request_names;  // how often each was queued
    std::vector<std::string> m_test_poll_request_order;    // names in the order they were queued (real: sent so)
    void PollRequest(canbus*, const std::string& name, const std::shared_ptr<OvmsPoller::PollSeriesEntry>& series) {
        m_test_poll_requests[name] = series;
        m_test_poll_request_count++;
        m_test_poll_request_names[name]++;
        m_test_poll_request_order.push_back(name);
    }
    bool m_test_remove_fails = false;  // real: RemovePollRequest gives up if it can't lock the poller in 3 s
    void RemovePollRequest(canbus*, const std::string& name) {
        if (m_test_remove_fails) return;
        auto it = m_test_poll_requests.find(name);
        if (it == m_test_poll_requests.end()) return;
        auto once = std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(it->second);
        m_test_poll_requests.erase(it);
        if (once) once->Fail(POLLSINGLE_TIMEOUT);
    }
    // Battery cell functions (subset): a set is published once every value arrived since the last restart; values
    // outside the limits are ignored, so such a set never completes.
    struct BmsSet {
        std::vector<float> values;
        std::vector<bool> seen;
        float low = -1e9f, high = 1e9f;
        int sets = 0;  // complete sets
        void Arrange(int n) { values.assign(n, 0); seen.assign(n, false); }
        void Restart() { seen.assign(seen.size(), false); }
        void Set(int i, float v, const char* metric, OvmsMetricFloat* min, OvmsMetricFloat* max) {
            if (i < 0 || i >= (int)values.size() || v < low || v > high) return;
            values[i] = v;
            seen[i] = true;
            for (bool s : seen) if (!s) return;
            g_metrics.vectors[metric] = std::vector<double>(values.begin(), values.end());
            // As the framework: 0 means "not set yet" (so a value of exactly 0 is lost).
            float lo = 0, hi = 0;
            for (float x : values) {
                if (lo == 0 || x < lo) lo = x;
                if (hi == 0 || x > hi) hi = x;
            }
            min->SetValue(lo);
            max->SetValue(hi);
            sets++;
            Restart();
        }
    };
    BmsSet m_test_bms_v, m_test_bms_t;
    void BmsSetCellArrangementVoltage(int readings, int) { m_test_bms_v.Arrange(readings); }
    void BmsSetCellArrangementTemperature(int readings, int) { m_test_bms_t.Arrange(readings); }
    void BmsSetCellLimitsVoltage(float min, float max) { m_test_bms_v.low = min; m_test_bms_v.high = max; }
    void BmsSetCellLimitsTemperature(float min, float max) { m_test_bms_t.low = min; m_test_bms_t.high = max; }
    void BmsSetCellDefaultThresholdsVoltage(float, float, float = -1, float = -1) {}
    void BmsSetCellDefaultThresholdsTemperature(float, float) {}
    void BmsRestartCellVoltages() { m_test_bms_v.Restart(); }
    void BmsRestartCellTemperatures() { m_test_bms_t.Restart(); }
    void BmsSetCellVoltage(int i, float v) {
        m_test_bms_v.Set(i, v, "ms_v_bat_cell_voltage", StandardMetrics.ms_v_bat_pack_vmin,
                         StandardMetrics.ms_v_bat_pack_vmax);
    }
    void BmsSetCellTemperature(int i, float v) {
        m_test_bms_t.Set(i, v, "ms_v_bat_cell_temp", StandardMetrics.ms_v_bat_pack_tmin,
                         StandardMetrics.ms_v_bat_pack_tmax);
    }

    uint8_t m_test_septime = 25;  // real default: 25 ms
    void PollSetResponseSeparationTime(uint8_t septime) { m_test_septime = septime; }
    virtual void PollerStateTicker(canbus*) {}
    virtual void ConfigChanged(OvmsConfigParam*) {}
    // Real: ShuttingDown() sets m_is_shutdown and deregisters the poller callbacks, then the factory deletes
    // the vehicle once IsShutdown() is true.
    bool m_is_shutdown = false;
    void ShuttingDown() { m_is_shutdown = true; }
    virtual bool IsShutdown() { return m_is_shutdown; }
    virtual void IncomingPollReply(const OvmsPoller::poll_job_t&, uint8_t*, uint8_t) {}
    virtual void IncomingPollError(const OvmsPoller::poll_job_t&, int32_t) {}
    virtual void IncomingPollTxCallback(const OvmsPoller::poll_job_t&, bool) {}

    virtual void IncomingFrameCan1(CAN_frame_t*) {}
    virtual void IncomingFrameCan2(CAN_frame_t*) {}
    virtual void IncomingFrameCan3(CAN_frame_t*) {}
    virtual void Ticker1(uint32_t) {}
    virtual void Ticker10(uint32_t) {}
    bool PinCheck(const char* /*pin*/) { return true; }  // always pass in tests
    void NotifyChargeStart() {}
    void NotifyChargeStopped() {}

    virtual vehicle_command_t CommandLock(const char*)   { return NotImplemented; }
    virtual vehicle_command_t CommandUnlock(const char*) { return NotImplemented; }
    virtual vehicle_command_t CommandWakeup()                 { return NotImplemented; }
    virtual vehicle_command_t CommandClimateControl(bool)     { return NotImplemented; }
    virtual vehicle_command_t CommandSetChargeCurrent(uint16_t){ return NotImplemented; }
    virtual vehicle_command_t CommandStartCharge()            { return NotImplemented; }
    virtual vehicle_command_t CommandStopCharge()             { return NotImplemented; }
    virtual ~OvmsVehicle() {
        // A can1 from MyPcpApp belongs to the test (also when set by MyPollers.RegisterCanBus).
        if (m_can1 != MyPcpApp.FindDeviceByName("can1")) delete m_can1;
        delete m_can2;
        delete m_can3;
    }
};
