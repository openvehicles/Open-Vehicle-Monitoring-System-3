/*
;    Project:       Open Vehicle Monitor System
;    Date:          14th March 2017
;
;    Changes:
;    1.0  Initial release
;
;    (C) 2011       Michael Stegen / Stegen Electronics
;    (C) 2011-2017  Mark Webb-Johnson
;    (C) 2011        Sonny Chen @ EPRO/DX
;
; Permission is hereby granted, free of charge, to any person obtaining a copy
; of this software and associated documentation files (the "Software"), to deal
; in the Software without restriction, including without limitation the rights
; to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
; copies of the Software, and to permit persons to whom the Software is
; furnished to do so, subject to the following conditions:
;
; The above copyright notice and this permission notice shall be included in
; all copies or substantial portions of the Software.
;
; THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
; IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
; FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
; AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
; LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
; OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
; THE SOFTWARE.
*/

#ifndef __ESP32WIFI_H__
#define __ESP32WIFI_H__

#include <string>
#include <stdint.h>
#include "pcp.h"
#include "esp_err.h"
#include "esp_wifi.h"
#include "ovms.h"
#include "ovms_events.h"
#include "ovms_mutex.h"
#if ESP_IDF_VERSION_MAJOR >= 4
#include "esp_netif.h"
#else
#include "tcpip_adapter.h"
#endif
#if ESP_IDF_VERSION_MAJOR >= 5
#include <esp_mac.h>
#endif

typedef enum {
    ESP32WIFI_MODE_OFF = 0,   // Modem is off
    ESP32WIFI_MODE_CLIENT,    // Client mode
    ESP32WIFI_MODE_AP,        // Access point mode
    ESP32WIFI_MODE_APCLIENT,  // Access point + Client mode
    ESP32WIFI_MODE_SCAN,      // SCAN mode
    ESP32WIFI_MODE_MAX
} esp32wifi_mode_t;

class esp32wifi : public pcp, public InternalRamAllocated
  {
  public:
    esp32wifi(const char* name);
    ~esp32wifi();

  public:
    void AutoInit();
    void Restart();
    void SetPowerMode(PowerMode powermode);
    void PowerUp();
    void PowerDown();
    void AP2ClientCheck();
    void AP2ClientSwitch();

  public:
    void StartClientMode(std::string ssid, std::string password, uint8_t* bssid=NULL);
    void StartAccessPointMode(std::string ssid, std::string password);
    void StartAccessPointClientMode(std::string apssid, std::string appassword, std::string stassid, std::string stapassword, uint8_t* stabssid=NULL);
    void StopStation();
    void StartConnect();
    void Reconnect(OvmsWriter* writer, int delay_secs=1);
    int GetScanTime(wifi_active_scan_time_t& active);
    void Scan(OvmsWriter* writer, bool json=false);
    esp32wifi_mode_t GetMode();
    std::string GetSSID();
    std::string GetAPSSID();
    void UpdateNetMetrics();
    void AdjustTaskPriority();
    void StartDhcpClient();
    void SetSTAWifiIP(std::string ip="", std::string sn="", std::string gw="");
    void SetAPWifiBW();
    void SetSTAWifiMAC(std::string ssid="");
    bool WifiHasIp();
    bool IsWifiOnline();
    int GetFlapTimeout() const { return m_flap_timeout; }
    bool IsFlapPaused(const uint8_t* bssid, const char* ssid, uint32_t* remaining = nullptr);
    void ResetFlapPause();

  public:
    void EventWifiStaState(std::string event, void* data);
    void EventWifiGotIp(std::string event, void* data);
    void EventWifiLostIp(std::string event, void* data);
    void EventWifiStaConnected(std::string event, void* data);
    void EventWifiStaDisconnected(std::string event, void* data);
    void EventWifiApState(std::string event, void* data);
    void EventWifiApUpdate(std::string event, void* data);
    void EventTimer1(std::string event, void* data);
    void EventWifiScanDone(std::string event, void* data);
    void EventSystemShuttingDown(std::string event, void* data);
    void OutputStatus(int verbosity, OvmsWriter* writer);
    void SupportSummary(OvmsWriter* writer);
    void ConfigChanged(std::string event, void *data);

  protected:
    bool m_poweredup;
    OvmsRecMutex m_mutex;
    esp32wifi_mode_t m_mode;
    std::string m_sta_ssid;
    std::string m_sta_password;
    bool m_sta_bssid_set;
    uint8_t m_sta_bssid[6];
    std::string m_ap_ssid;
    std::string m_ap_password;
    uint8_t m_previous_reason;
    uint8_t m_mac_sta[6];
    uint8_t m_mac_ap[6];
#if ESP_IDF_VERSION_MAJOR >= 4
    esp_netif_ip_info_t m_ip_info_sta;
    esp_netif_ip_info_t m_ip_info_ap;
    esp_netif_ip_info_t m_ip_static_sta;
    esp_netif_dns_info_t m_dns_static_sta;
#else
    tcpip_adapter_ip_info_t m_ip_info_sta;
    tcpip_adapter_ip_info_t m_ip_info_ap;
    tcpip_adapter_ip_info_t m_ip_static_sta;
    tcpip_adapter_dns_info_t m_dns_static_sta;
#endif
    wifi_init_config_t m_wifi_init_cfg;
    wifi_config_t m_wifi_ap_cfg;
    wifi_config_t m_wifi_sta_cfg;
    bool m_sta_connected;
    uint32_t m_sta_reconnect;
    wifi_ap_record_t m_sta_ap_info;
    int m_sta_rssi;                              // smoothed RSSI [dBm/10]
    float m_good_dbm;
    float m_bad_dbm;
    bool m_good_signal;
    bool m_sta_bad_signal;
    bool m_manual_disconnect;
    int m_flap_timeout;                          //!< Wifi flapping reconnect pause timeout in minutes (0 = disabled, default 0)
    static constexpr size_t WIFI_FLAP_MAX_ENTRIES = 3;  //!< Maximum number of flapping stations to track
    struct wifi_flap_entry_t
      {
      uint32_t cooldown_until;                   //!< Monotonic timestamp until reconnect is paused (0 = unused)
      uint32_t ssid_crc;                         //!< CRC32 of flapping station SSID (0 = none)
      uint8_t bssid[6];                          //!< BSSID of flapping station
      };
    wifi_flap_entry_t m_flap_entries[WIFI_FLAP_MAX_ENTRIES];
    int m_ap2client_timeout;                     //!< Wifi Mode APClient to client timeout in minutes
    bool m_ap2client_enabled;                    //!< Wifi Mode APClient to client enable/disable
    bool m_ap2client_active;                     //!< Wifi Mode APClient enabled and timeout not reached
  };

#endif //#ifndef __ESP32WIFI_H__
