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

#include "ovms_log.h"
static const char *TAG = "cellular";

#include <string.h>
#include <cctype>
#include <algorithm>
#include <functional>
#include <codecvt>
#include <locale>
#include "ovms_cellular.h"
#include "ovms_sms.h"
#include "ovms_peripherals.h"
#include "ovms_netmanager.h"
#include "metrics_standard.h"
#include "ovms_config.h"
#include "ovms_events.h"
#include "ovms_notify.h"
#include "ovms_boot.h"
#include "ovms_module.h"
#include "ovms_time.h"

////////////////////////////////////////////////////////////////////////////////
// Global convenience variables

modem* MyModem = NULL;

// retry counter to avoid tight NetLoss loops
static int s_netloss_retries = 0;
static const int s_netloss_retry_limit = 3;

////////////////////////////////////////////////////////////////////////////////
// General utility functions

#define GPS_SHALL_START() \
  (!m_ota_flashing && (m_gps_usermode == GUM_START || (m_gps_usermode == GUM_DEFAULT && m_gps_enabled && \
    (m_gps_parkpause <= 0 || StdMetrics.ms_v_env_parktime->AsInt() < m_gps_parkpause))))
#define GPS_SHALL_STOP() \
  (m_gps_usermode == GUM_STOP || (m_gps_usermode == GUM_DEFAULT && m_gps_enabled && \
    (m_gps_parkpause > 0 && StdMetrics.ms_v_env_parktime->AsInt() >= m_gps_parkpause)))


const char* ModemState1Name(modem::modem_state1_t state)
  {
  switch (state)
    {
    case modem::None:            return "None";
    case modem::CheckPowerOff:   return "CheckPowerOff";
    case modem::PoweringOn:      return "PoweringOn";
    case modem::Identify:        return "Identify";
    case modem::PoweredOn:       return "PoweredOn";
    case modem::MuxStart:        return "MuxStart";
    case modem::NetWait:         return "NetWait";
    case modem::NetStart:        return "NetStart";
    case modem::NetLoss:         return "NetLoss";
    case modem::NetHold:         return "NetHold";
    case modem::NetSleep:        return "NetSleep";
    case modem::NetMode:         return "NetMode";
    case modem::NetDeepSleep:    return "NetDeepSleep";
    case modem::PoweringOff:     return "PoweringOff";
    case modem::PoweredOff:      return "PoweredOff";
    case modem::PowerOffOn:      return "PowerOffOn";
    case modem::Development:     return "Development";
    default:                     return "Undefined";
    };
  }

const char* ModemNetRegName(modem::network_registration_t netreg)
  {
  switch (netreg)
    {
    case modem::NotRegistered:               return "NotRegistered";
    case modem::DeniedRegistration:          return "DeniedRegistration";
    case modem::Searching:                   return "Searching";
    case modem::Registered:                  return "Registered";
    case modem::RegisteredEmergencyServices: return "RegisteredEmergencyServices";
    case modem::RegisteredRoamingSMS:        return "RegisteredRoamingSMS";
    case modem::RegisteredRoaming:           return "RegisteredRoaming";
    case modem::RegisteredHomeSMS:           return "RegisteredHomeSMS";
    case modem::RegisteredHome:              return "RegisteredHome";
    default:                                 return "Unknown";
    };
  }


////////////////////////////////////////////////////////////////////////////////
// The modem task itself.
// This runs as a freertos task, controlling the modem via a state diagram.

static void MODEM_task(void *pvParameters)
  {
  modem *me = (modem*)pvParameters;
  me->Task();
  }

void modem::Task()
  {
  modem_or_uart_event_t event;
  uart_event_type_t last_err_type = UART_EVENT_MAX;
  uint8_t data[256];

  // Init UART:
  ESP_LOGD(TAG, "UART init");
  uart_config_t uart_config =
    {
    .baud_rate = m_baud,
    .data_bits = UART_DATA_8_BITS,
    .parity = UART_PARITY_DISABLE,
    .stop_bits = UART_STOP_BITS_1,
    .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
    .rx_flow_ctrl_thresh = 122,
#if ESP_IDF_VERSION_MAJOR < 5
    .use_ref_tick = 0,
#else
    .source_clk = UART_SCLK_DEFAULT,
#endif
    };
  uart_param_config(m_uartnum, &uart_config);
  uart_set_pin(m_uartnum, m_txpin, m_rxpin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
  uart_driver_install(m_uartnum,
    CONFIG_OVMS_HW_CELLULAR_MODEM_UART_SIZE,
    CONFIG_OVMS_HW_CELLULAR_MODEM_UART_SIZE,
    CONFIG_OVMS_HW_CELLULAR_MODEM_QUEUE_SIZE,
    (QueueHandle_t*)&m_queue,
    ESP_INTR_FLAG_LEVEL2);

  // Lower RX FIFO full threshold from ESP-IDF default (120/128 bytes = 0.69ms margin)
  // to 32 bytes (96 bytes = 8.33ms margin at 115200 baud) to prevent hardware FIFO
  // overflows during SPI flash write operations when hardware flow control is unavailable:
  uart_intr_config_t uart_intr = {};
  uart_intr.intr_enable_mask = UART_RXFIFO_FULL_INT_ENA_M
                               | UART_RXFIFO_TOUT_INT_ENA_M
                               | UART_FRM_ERR_INT_ENA_M
                               | UART_RXFIFO_OVF_INT_ENA_M
                               | UART_BRK_DET_INT_ENA_M
                               | UART_PARITY_ERR_INT_ENA_M;
  uart_intr.rx_timeout_thresh = 10;
  uart_intr.txfifo_empty_intr_thresh = 10;
  uart_intr.rxfifo_full_thresh = 32;
  uart_intr_config(m_uartnum, &uart_intr);

  // Queue processing loop:
  while (m_task)
    {
    if (xQueueReceive(m_queue, (void *)&event, (portTickType)portMAX_DELAY))
      {
      if (event.uart.type <= UART_EVENT_MAX)
        {
        // Must be a UART event
        switch(event.uart.type)
          {
          case UART_BUFFER_FULL:
            m_err_uart_buffer_full++;
            if (last_err_type != event.uart.type || m_err_uart_buffer_full % 16 == 0)
              ESP_LOGW(TAG, "UART ring buffer full [cnt=%u]", m_err_uart_buffer_full);
            last_err_type = event.uart.type;
            FALLTHROUGH;

          case UART_DATA:
            {
            size_t buffered_size = event.uart.size;
            if (event.uart.type == UART_BUFFER_FULL || buffered_size == 0)
              uart_get_buffered_data_len(m_uartnum, &buffered_size);
            if (buffered_size == 0 && event.uart.type == UART_BUFFER_FULL)
              uart_flush(m_uartnum);
            while (buffered_size > 0)
              {
              if (buffered_size>sizeof(data)) buffered_size = sizeof(data);
              int len = uart_read_bytes(m_uartnum, (uint8_t*)data, buffered_size, 100 / portTICK_RATE_MS);

              if (!m_buffer.Push(data,len))
                {
                m_err_driver_buffer_full++;
                if (last_err_type != event.uart.type || m_err_driver_buffer_full % 16 == 0)
                  ESP_LOGW(TAG, "UART driver buffer overflow [cnt=%u]", m_err_driver_buffer_full);
                last_err_type = event.uart.type;
                }

              if (m_state1 == Development)
                { DevelopmentHexDump("rx", (const char*)data, len); }

              uart_get_buffered_data_len(m_uartnum, &buffered_size);

              modem_state1_t newstate = State1Activity();
              if ((newstate != m_state1)&&(newstate != None))
                { SetState1(newstate); }
              }
            }
            break;

          case UART_FIFO_OVF:
            uart_flush(m_uartnum);
            m_err_uart_fifo_ovf++;
            if (last_err_type != event.uart.type || m_err_uart_fifo_ovf % 16 == 0)
              ESP_LOGW(TAG, "UART hw fifo overflow [cnt=%u]", m_err_uart_fifo_ovf);
            last_err_type = event.uart.type;
            break;

          case UART_BREAK:
            ESP_LOGD(TAG, "UART rx break");
            break;

          case UART_PARITY_ERR:
            m_err_uart_parity++;
            if (last_err_type != event.uart.type || m_err_uart_parity % 16 == 0)
              ESP_LOGW(TAG, "UART parity check error [cnt=%u]", m_err_uart_parity);
            last_err_type = event.uart.type;
            break;

          case UART_FRAME_ERR:
            m_err_uart_frame++;
            if (last_err_type != event.uart.type || m_err_uart_frame % 16 == 0)
              ESP_LOGW(TAG, "UART frame error [cnt=%u]", m_err_uart_frame);
            last_err_type = event.uart.type;
            break;

          case UART_PATTERN_DET:
            ESP_LOGD(TAG, "UART pattern detected");
            break;

          default:
            ESP_LOGD(TAG, "UART unknown event type: %d", event.uart.type);
            break;
          }
        }
      else
        {
        // Must be a MODEM event
        switch (event.event.type)
          {
          case SETSTATE:
            {
            // Handle queued state change request
            SetState1(event.event.data.newstate);
            }
            break;

          case TICKER1:
            {
            m_state1_ticker++;
            modem_state1_t newstate = State1Ticker1();
            if ((newstate != m_state1)&&(newstate != None))
              {
              // Handle direct state transitions
              ESP_LOGD(TAG, "State transition %s => %s",
                ModemState1Name(m_state1),
                ModemState1Name(newstate));
              SetState1(newstate);
              }
            else
              {
              // Handle auto-state transitions
              if (m_state1_timeout_ticks > 0)
                {
                m_state1_timeout_ticks--;
                if (m_state1_timeout_ticks <= 0)
                  {
                  ESP_LOGD(TAG, "State timeout %s => %s",
                    ModemState1Name(m_state1),
                    ModemState1Name(m_state1_timeout_goto));
                  SetState1(m_state1_timeout_goto);
                  }
                }
              }
            }
            break;

          case SHUTDOWN:
            m_task = 0;
            break;

          default:
            break;
          }
        }
      }
    
    if (m_state1 == PoweredOff && MyBoot.IsShuttingDown())
      {
      m_task = 0;
      }
    }

  // Shutdown:
  ESP_LOGD(TAG, "UART shutdown");
  m_queue = 0;
  uart_wait_tx_done(m_uartnum, portMAX_DELAY);
  uart_flush(m_uartnum);
  uart_driver_delete(m_uartnum);

  if (MyBoot.IsShuttingDown()) MyBoot.ShutdownReady(TAG);

  uint32_t minstackfree = uxTaskGetStackHighWaterMark(NULL);
  ESP_LOGD(TAG, "UART task done, min stack free=%u", minstackfree);
  vTaskDelete(NULL);
  }

////////////////////////////////////////////////////////////////////////////////
// The modem
// This class implement an OVMS PCP for modem control

modem::modem(const char* name, uart_port_t uartnum, int baud, int rxpin, int txpin, int pwregpio, int dtregpio)
  : pcp(name), m_buffer(CONFIG_OVMS_HW_CELLULAR_MODEM_BUFFER_SIZE)
  {
  MyModem = this;
  m_task = 0;
  m_uartnum = uartnum;
  m_baud = baud;
  m_pwregpio = pwregpio;
  m_dtregpio = dtregpio;
  m_rxpin = rxpin;
  m_txpin = txpin;
  m_state1 = None;
  m_state1_ticker = 0;
  m_state1_timeout_goto = None;
  m_state1_timeout_ticks = -1;
  m_state1_userdata = 0;
  m_netmode_ppp_wait = 0;
  m_line_unfinished = -1;
  m_line_unfinished_ticks = 0;
  m_line_buffer.clear();
  m_sms_poll_pending = false;
  m_sms_polled_reg = false;
  m_sms_poll_retry_ticks = 0;
  m_sms_poll_retries = 0;
  m_sms_poll_task_running = false;
  m_netreg = Unknown;
  for (size_t k=0; k<CELLULAR_NETREG_COUNT; k++) { m_netreg_d[k] = Unknown; }
  m_netreg_retry_ticks = 0;
  m_net_type_auto_override = false;
  m_provider = "";
  m_sq = 99; // Unknown
  m_good_signal = false;
  m_powermode = Off;
  m_pincode_required = false;
  m_err_uart_fifo_ovf = 0;
  m_err_uart_buffer_full = 0;
  m_err_uart_parity = 0;
  m_err_uart_frame = 0;
  m_err_driver_buffer_full = 0;
  m_nmea = NULL;
  m_gps_hot_start = false;
  m_gps_enabled = false;
  m_gsmtime_enabled = false;
  m_autotz_enabled = false;
  m_auto_tz.clear();
  m_gps_usermode = GUM_DEFAULT;
  m_gps_parkpause = 0;
  m_gps_stopticker = 0;
  m_gps_startticker = 0;
  m_ota_flashing = false;
  m_nmea_ota_paused = false;
  m_mux = NULL;
  m_ppp = NULL;
  m_driver = NULL;
  m_cmd_running = false;
  m_cmd_output.clear();

  ClearNetMetrics();
  StartTask();

  using std::placeholders::_1;
  using std::placeholders::_2;
  MyEvents.RegisterEvent(TAG, "ticker.1", std::bind(&modem::Ticker, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "system.shuttingdown", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "vehicle.on", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "vehicle.off", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "vehicle.awake", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "system.modem.gpsstop", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "system.modem.gotgps", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "system.modem.gpsstart", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "ota.flash.starting", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "ota.flash.done", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "ota.flash.abort", std::bind(&modem::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "config.mounted", std::bind(&modem::ConfigChanged, this, _1, _2));
  MyEvents.RegisterEvent(TAG, "config.changed", std::bind(&modem::ConfigChanged, this, _1, _2));
  ConfigChanged("config.mounted", NULL);
  }

modem::~modem()
  {
  StopTask();
  if (m_driver != NULL)
    {
    delete m_driver;
    m_driver = NULL;
    }
  MyModem = NULL;
  }

////////////////////////////////////////////////////////////////////////////////
// Modem power control and initialisation

void modem::SetPowerMode(PowerMode powermode)
  {
  PowerMode original = m_powermode;
  pcp::SetPowerMode(powermode);

  switch (powermode)
    {
    case On:
    case Sleep:
    case DeepSleep:
      if ((original!=On)&&(original!=Sleep)&&(original!=DeepSleep))
        SendSetState1(PowerOffOn); // We are not in the task, so queue the state change
        // We don't know the actual power state of the modem, it can be still powered on
        // after a crash. PowerOffOn initiates a power cycle, which works in any case.
      break;

    case Off:
      SendSetState1(PoweringOff); // We are not in the task, so queue the state change
      break;

    case Devel:
      SendSetState1(Development); // We are not in the task, so queue the state change
      break;

    default:
      break;
    }
  }

bool modem::ModemIsNetMode()
  {
  return m_state1 == NetMode;
  }

void modem::AutoInit()
  {
  if (MyConfig.GetParamValueBool("auto", "modem", false))
    SetPowerMode(On);
  }

void modem::Restart()
  {
  if (m_driver == NULL)
    {
    ESP_LOGI(TAG, "Restart");
    if (MyConfig.GetParamValueBool("auto", "modem", false))
      SendSetState1((GetState1() != PoweredOff) ? PowerOffOn : PoweringOn);
    else
      SendSetState1(PoweringOff);
    }
  else
    { m_driver->Restart(); }
  }

void modem::PowerOff()
  {
  if (m_driver == NULL)
    {
    ESP_LOGW(TAG, "Cannot power off, as modem driver is not loaded");
    }
  else
    { m_driver->PowerOff(); }
  }

void modem::PowerCycle()
  {
  if (m_driver == NULL)
    {
    ESP_LOGW(TAG, "Cannot power cycle, as modem driver is not loaded");
    }
  else
    { m_driver->PowerCycle(); }
  }

void modem::PowerSleep(bool onoff)
  {
  if (m_driver == NULL)
    {
    ESP_LOGW(TAG, "Cannot power sleep, as modem driver is not loaded");
    }
  else
    { m_driver->PowerSleep(onoff); }
  }

void modem::SupportSummary(OvmsWriter* writer, bool debug /*=FALSE*/)
  {
  writer->puts("MODEM Status");

  if (m_pincode_required)
    {
    writer->printf("  PIN: SIM card PIN code required.\n");
    if (MyConfig.GetParamValueBool("modem","wrongpincode"))
      writer->printf("       Error: Wrong PIN (%s) entered\n", MyConfig.GetParamValue("modem","pincode").c_str());
    }

  writer->printf("  Model: %s\n",m_model.c_str());
  writer->printf("  Revision: %s\n",StandardMetrics.ms_m_net_mdm_model->AsString().c_str());

  if (m_powermode != Off)
    {
    writer->printf("  Network Registration: %s\n    Provider: %s\n    Signal: %d dBm\n    Mode: %s\n",
      ModemNetRegName(m_netreg),
      m_provider.c_str(),
      UnitConvert(sq, dbm, m_sq),
      StandardMetrics.ms_m_net_mdm_mode->AsString().c_str());
    // writer->printf("    GSM Registration:   %s\n",ModemNetRegName(m_netreg_d[NRT_GSM]));
    // writer->printf("    GPRS Registration:  %s\n",ModemNetRegName(m_netreg_d[NRT_GPRS]));
    // writer->printf("    EPS Registration:   %s\n",ModemNetRegName(m_netreg_d[NRT_EPS]));
    if (debug)
      {
      writer->printf("    Time: %s\n",
        MyConfig.GetParamValueBool("modem", "enable.gsmtime", false) ? "enabled" : "disabled");
      writer->printf("    Auto TZ: %s\n",
        MyConfig.GetParamValueBool("modem", "enable.autotz", false) ? "enabled" : "disabled");
      }
    }

  writer->printf("  State: %s\n", ModemState1Name(m_state1));
  if (debug)
    {
    writer->printf("    Ticker: %d\n    User Data: %d\n",
      m_state1_ticker,
      m_state1_userdata);
    writer->printf(
      "  UART:\n"
      "    FIFO overflows: %u\n"
      "    Buffer overflows: %u\n"
      "    Parity errors: %u\n"
      "    Frame errors: %u\n"
      "    Driver Buffer overflows: %u\n"
      , m_err_uart_fifo_ovf
      , m_err_uart_buffer_full
      , m_err_uart_parity
      , m_err_uart_frame
      , m_err_driver_buffer_full);

    if (m_state1_timeout_goto != None)
      {
      writer->printf("    State Timeout Goto: %s (in %d seconds)\n",
        ModemState1Name(m_state1_timeout_goto),
        m_state1_timeout_ticks);
      }
    }

  if (m_mux)
    {
    writer->printf("  Mux: Status %s\n", m_mux->IsMuxUp()?"up":"down");
    if (debug)
      {
      writer->printf("    Open Channels: %d\n", m_mux->m_openchannels);
      writer->printf("    Framing Errors: %" PRId32 "\n", m_mux->m_framingerrors);
      writer->printf("    RX frames: %" PRId32 "\n", m_mux->m_rxframecount);
      writer->printf("    TX frames: %" PRId32 "\n", m_mux->m_txframecount);
      writer->printf("    Last RX frame: %" PRId32 " sec(s) ago\n", m_mux->GoodFrameAge());
      }
    }
  else
    {
    writer->puts("  Mux: Not running");
    }

  if (m_ppp == NULL)
    {
    writer->puts("  PPP: Not running");
    }
  else
    {
    if (m_ppp->m_connected)
      {
      writer->printf("  PPP: Connected on channel: #%d\n", m_ppp->m_channel);
      writer->printf("     Online: %s (V2/V3 check: %s)\n",
        MyNetManager.IsModemOnline() ? "yes" : "no",
        MyNetManager.IsV2V3ConnCheckEnabled() ? "enabled" : "disabled");
      }
    else
      {
      writer->puts("  PPP: Not connected");
      }
    if (debug)
      {
      writer->printf("     Connects: %d\n", m_ppp->m_connectcount);
      }
    if (m_ppp->m_lasterrcode > 0)
      {
      writer->printf("     Last Error: %s\n", m_ppp->ErrCodeName(m_ppp->m_lasterrcode));
      }
    }

  if (m_nmea==NULL)
    {
    writer->puts("  GPS: Not running");
    }
  else
    {
    if (m_nmea->m_connected)
      {
      writer->printf("  GPS: Connected on channel: #%d\n", m_nmea->m_channel);
      }
    else
      {
      writer->puts("  GPS: Not connected");
      }
    if (debug)
      {
      writer->printf("     Status: %s\n",
        MyConfig.GetParamValueBool("modem", "enable.gps", false) ? "enabled" : "disabled");
      writer->printf("     Time: %s\n",
        MyConfig.GetParamValueBool("modem", "enable.gpstime", false) ? "enabled" : "disabled");
      }
    }
  }

////////////////////////////////////////////////////////////////////////////////
// Modem state diagram implementation

void modem::SetState1(modem_state1_t newstate)
  {
  m_state1_timeout_ticks = -1;
  m_state1_timeout_goto = None;
  if (m_state1 != None) State1Leave(m_state1);
  State1Enter(newstate);
  }

modem::modem_state1_t modem::GetState1()
  {
  return m_state1;
  }

void modem::State1Leave(modem_state1_t oldstate)
  {
  if (m_driver)
    {
    // See if the driver want's to override our default behaviour
    if (m_driver->State1Leave(oldstate)) return;
    }

  switch (oldstate)
    {
    case CheckPowerOff:
      break;
    case PoweringOn:
      break;
    case Identify:
      break;
    case PoweredOn:
      break;
    case NetMode:
      break;
    case NetDeepSleep:
      break;
    case PoweringOff:
      break;
    case PoweredOff:
      break;
    case Development:
      break;
    default:
      break;
    }
  }

void modem::State1Enter(modem_state1_t newstate)
  {
  m_state1 = newstate;
  m_state1_ticker = 0;
  m_state1_userdata = 0;

  if (m_driver == NULL)
    {
    // Register a default modem driver
    std::string driver = MyConfig.GetParamValue("modem", "driver","auto");
    SetCellularModemDriver(driver.c_str());
    }

  ESP_LOGI(TAG, "State: Enter %s state",ModemState1Name(newstate));

  if (newstate == PoweringOn || newstate == PoweringOff || newstate == PoweredOff || newstate == PowerOffOn)
    {
    m_line_unfinished = -1;
    m_line_unfinished_ticks = 0;
    m_line_buffer.clear();
    m_sms_poll_pending = false;
    m_sms_polled_reg = false;
    m_sms_poll_retry_ticks = 0;
    m_sms_poll_retries = 0;
    }
  else if (newstate == PoweredOn)
    {
    m_sms_poll_pending = true;
    m_sms_polled_reg = false;
    m_sms_poll_retry_ticks = 0;
    m_sms_poll_retries = 0;
    }

  // See if the driver want's to override our default behaviour
  if (m_driver->State1Enter(newstate)) {
    m_powermode = newstate == PoweredOn ? On : Off;
    return;
  }

  switch (m_state1)
    {
    case CheckPowerOff:
      ClearNetMetrics();
      m_state1_timeout_ticks = 15;
      m_state1_timeout_goto = PoweredOff;
      break;

    case PoweringOn:
      StopPPP();
      StopNMEA();
      StopMux();
      m_buffer.EmptyAll();
      if ( (strcmp(m_driver->GetModel(),"auto") != 0) &&
           (MyConfig.GetParamValue("modem", "driver","auto").compare("auto")==0) )
        {
        SetCellularModemDriver("auto");
        }
      ClearNetMetrics();
      MyEvents.SignalEvent("system.modem.poweringon", NULL);
      PowerCycle();
      m_state1_timeout_ticks = 30;
      m_state1_timeout_goto = PoweringOn;
      break;

    case Identify:
      m_state1_timeout_ticks = 30;
      m_state1_timeout_goto = PowerOffOn;
      break;

    case PoweredOn:
      ClearNetMetrics();
      MyEvents.SignalEvent("system.modem.poweredon", NULL);
      m_powermode = On;
      m_state1_timeout_ticks = 30;
      m_state1_timeout_goto = PoweringOn;
      break;

    case MuxStart:
      MyEvents.SignalEvent("system.modem.muxstart", NULL);
      m_state1_timeout_ticks = 120;
      m_state1_timeout_goto = PoweringOn;
      StartMux();
      break;

    case NetWait:
      MyEvents.SignalEvent("system.modem.netwait", NULL);
      if (m_ppp != NULL && !m_ppp->m_connected)
        {
        // Guard against calling muxtx before MUX POLL channel is actually open (was causing crash):
        if (m_mux && m_mux->IsChannelOpen(m_mux_channel_POLL))
          {
          muxtx(m_mux_channel_POLL, "AT+CGATT=1\r\n");
          }
        else
          {
          ESP_LOGD(TAG, "Deferring CGATT attach: POLL channel not yet open");
          }
        }
      if (GPS_SHALL_START())
        StartNMEA();
      break;

    case NetStart:
      MyEvents.SignalEvent("system.modem.netstart", NULL);
      m_state1_timeout_ticks = 30;
      m_state1_timeout_goto = PowerOffOn;
      break;

    case NetLoss:
      MyEvents.SignalEvent("system.modem.netloss", NULL);
      s_netloss_retries++;      // increment NetLoss retry counter
      m_state1_timeout_ticks = 10;
      m_state1_timeout_goto = NetWait;

      // If we've exceeded retry limit, escalate to a power cycle to break loops
      if (s_netloss_retries >= s_netloss_retry_limit)
        {
        ESP_LOGW(TAG, "NetLoss: retry limit exceeded -> forcing power cycle");
        m_state1_timeout_ticks = 3;
        m_state1_timeout_goto = PowerOffOn;
        break;
        }

      // Detach/stop PPP if connected or still negotiating:
      if (m_mux != NULL)
        {
        if (m_ppp != NULL && m_ppp->m_connected)
          {
          ESP_LOGI(TAG, "NetLoss: PPP connected - detaching PDP and stopping PPP");
          muxtx(m_mux_channel_POLL, "AT+CGATT=0\r\n");
          StopPPP();
          s_netloss_retries = 0;    // reset NetLoss retry counter
          }
        else if (m_ppp != NULL && !m_ppp->m_shutdown)
          {
          ESP_LOGI(TAG, "NetLoss: PPP negotiating - stopping PPP");
          StopPPP();
          }
        else
          {
          ESP_LOGI(TAG, "NetLoss: PPP not connected - skipping detach/StopPPP");
          }
        }
      break;

    case NetHold:
      MyEvents.SignalEvent("system.modem.nethold", NULL);
      break;

    case NetSleep:
      MyEvents.SignalEvent("system.modem.netsleep", NULL);
      StopPPP();
      StopNMEA();
      break;

    case NetMode:
      m_netmode_ppp_wait = 0;
      MyEvents.SignalEvent("system.modem.netmode", NULL);
      StartPPP();
      break;

    case NetDeepSleep:
      ClearNetMetrics();
      MyEvents.SignalEvent("system.modem.netdeepsleep", NULL);
      StopPPP();
      StopNMEA();
      break;

    case PoweringOff:
      ClearNetMetrics();
      StopPPP();
      StopNMEA();
      PowerOff();
      MyEvents.SignalEvent("system.modem.stop",NULL);
      m_state1_timeout_ticks = 20;
      m_state1_timeout_goto = CheckPowerOff;
      break;

    case PoweredOff:
      ClearNetMetrics();
      MyEvents.SignalEvent("system.modem.poweredoff", NULL);
      StopMux();
      if (m_driver)
        {
        delete m_driver;
        m_driver = NULL;
        m_model.clear();
        }
      m_powermode = Off;
      break;

    case PowerOffOn:
      ClearNetMetrics();
      StopPPP();
      StopNMEA();
      StopMux();
      MyEvents.SignalEvent("system.modem.stop",NULL);
      PowerCycle();
      m_state1_timeout_ticks = 3;
      m_state1_timeout_goto = PoweringOn;
      s_netloss_retries = 0;    // reset NetLoss retry counter
      break;

    case Development:
      break;

    default:
      break;
    }
  }

modem::modem_state1_t modem::State1Activity()
  {
  if (m_driver)
    {
    // See if the driver want's to override our default behaviour
    modem::modem_state1_t driverstate = m_driver->State1Activity(m_state1);
    if (driverstate == modem::None) return m_state1;
    if (driverstate != m_state1) return driverstate;
    }

  switch (m_state1)
    {
    case None:
      break;

    case CheckPowerOff:
      // We have activity, so modem is powered on
      m_buffer.EmptyAll(); // Drain it
      return PoweringOff;
      break;

    case PoweringOn:
      // We have activity, so modem is powered on
      m_buffer.EmptyAll(); // Drain it
      if (MyConfig.GetParamValue("modem", "driver","auto").compare("auto")==0)
        return Identify;
      else
        return PoweredOn;
      break;

    case Identify:
      if (IdentifyModel()) return PoweredOn;
      break;

    case PoweredOn:
      if (StandardIncomingHandler(m_mux_channel_CTRL, &m_buffer))
        {
        if (m_state1_ticker >= 20) return MuxStart;
        }
      break;

    case MuxStart:
    case NetWait:
    case NetStart:
    case NetHold:
    case NetSleep:
    case NetMode:
      if (m_mux != NULL)
        { m_mux->Process(&m_buffer); }
      break;

    case NetLoss:
    case NetDeepSleep:
    case PoweringOff:
      m_buffer.EmptyAll(); // Drain it
      break;

    case PoweredOff:
      // We shouldn't have any activity while powered off, so try again...
      return PoweringOff;
      break;

    case Development:
      if ((m_mux != NULL)&&(m_mux->IsMuxUp()))
        {
        m_mux->Process(&m_buffer);
        }
      else
        {
        size_t needed = m_buffer.UsedSpace();
        char* result = new char[needed+1];
        m_buffer.Pop(needed, (uint8_t*)result);
        result[needed] = 0;
        MyCommandApp.HexDump(TAG, "rx", result, needed);
        delete [] result;
        }
      break;

    default:
      break;
    }

  return None;
  }

modem::modem_state1_t modem::State1Ticker1()
  {
  if (m_line_unfinished >= 0 && ++m_line_unfinished_ticks >= 2)
    {
    FlushUnfinishedSms();
    }

  if (m_sms_poll_retry_ticks > 0)
    {
    if (--m_sms_poll_retry_ticks == 0)
      m_sms_poll_pending = true;
    }

  if (m_sms_poll_pending &&
      m_mux != NULL && m_mux->IsMuxUp() && m_mux->IsChannelOpen(m_mux_channel_CMD) &&
      !m_pincode_required &&
      (m_state1 == NetWait || m_state1 == NetStart || m_state1 == NetHold || m_state1 == NetMode) &&
      (m_netreg >= Registered || m_state1_ticker >= 3))
    {
    m_sms_poll_pending = false;
    if (MyConfig.GetParamValueBool("modem", "enable.sms"))
      RequestPollStoredSms();
    }

  if ((m_mux != NULL)&&(m_mux->GoodFrameAge() > 180)&&(m_state1 != Development))
    {
    // Mux is up, but we haven't had a good MUX frame in 3 minutes.
    // Let's assume the MUX has failed
    ESP_LOGW(TAG, "3 minutes since last MUX rx frame - assume MUX has failed");
    StopPPP();
    StopNMEA();
    StopMux();
    MyEvents.SignalEvent("system.modem.stop",NULL);
    PowerCycle();
    return PoweringOn;
    }

  if (m_driver)
    {
    // See if the driver want's to override our default behaviour
    modem::modem_state1_t driverstate = m_driver->State1Ticker1(m_state1);
    if (driverstate == modem::None) return m_state1;
    if (driverstate != m_state1) return driverstate;
    }

  if (m_netreg == DeniedRegistration || m_netreg == NotRegistered)
    {
    if (m_netreg_retry_ticks > 0)
      {
      m_netreg_retry_ticks--;
      }
    else
      {
      ESP_LOGW(TAG, "Network registration denied; trigger automatic network reselection");
      m_netreg_retry_ticks = 30; // retry every 30 seconds while still denied
      if (m_mux != NULL)
        {
        muxtx(m_mux_channel_CMD, "AT+COPS=0\r\n");
        }
      else
        {
        tx("AT+COPS=0\r\n");
        }
      }
    }
  else
    {
    m_netreg_retry_ticks = 0;
    }

  switch (m_state1)
    {
    case None:
      PowerCycle();
      return PoweringOff;
      break;

    case CheckPowerOff:
      m_buffer.EmptyAll(); // Drain it
      if (m_state1_ticker%3 == 0) tx("AT\r\n");
      break;

    case PoweringOn:
      if (m_state1_ticker%3 == 0) tx("AT\r\n");
      break;

    case Identify:
      tx("AT+CGMM\r\n");
      break;

    case PoweredOn:
      if (m_powermode == DeepSleep)
        {
        return NetDeepSleep; // Just hold, without starting the network
        }
      switch (m_state1_ticker)
        {
        case 8:
          UpdateNetworkType();
          break;
        case 10:
          tx("ATE0;S0=0;+CMEE=2;+CPIN?;+CREG=1;+CSQ\r\n");
          tx("AT+CTZU=1;+CTZR=1\r\n");
          tx("AT+CLIP=1\r\n");
          tx("AT+AUTOCSQ=1,1\r\n");
          break;
        case 11:
          tx("AT+CMGF=1;+CSDH=1;+CNMI=1,2,0,0,0\r\n");
          break;
        case 12:
          tx("AT+CGMR;+CICCID\r\n");
          break;
        case 20:
          tx("AT+CMUX=0\r\n");
          break;
        default:
          break;
        }
      break;

    case MuxStart:
      if (m_mux != NULL)
        {
        if (m_mux->IsMuxUp())
          return NetWait;
        if ((m_state1_ticker>5)&&((m_state1_ticker % 30) == 0) && m_mux->IsChannelOpen(m_mux_channel_POLL))
          { m_driver->StatusPoller(); }
        }
      break;

    case NetWait:
      if (m_powermode == Sleep)
        {
        return NetSleep; // Just hold, without starting the network
        }
      if (m_state1_ticker == 1)
        {
        // Check for exit out of this state...
        std::string p = MyConfig.GetParamValue("modem", "apn");
        if ((!MyConfig.GetParamValueBool("modem", "enable.net", true))||(p.empty()))
          return NetHold; // Just hold, without starting PPP
        }
      else if ((m_state1_ticker > 3)&&((m_netreg >= Registered)))
        return NetStart; // We have GSM, so start the network
      if ((m_mux != NULL)&&(m_state1_ticker>3)&&((m_state1_ticker % 10) == 0))
        { m_driver->StatusPoller(); }
      break;

    case NetStart:
      if (m_powermode == Sleep)
        {
        return NetSleep; // Just hold, without starting the network
        }
      if (m_state1_ticker == 1)
        {
        m_state1_userdata = 1;
        if (m_mux != NULL)
          {
          std::string apncmd("AT+CGDCONT=1,\"IP\",\"");
          apncmd.append(MyConfig.GetParamValue("modem", "apn"));
          apncmd.append("\";+CGDATA=\"PPP\",1\r\n");
          ESP_LOGD(TAG,"Netstart %s",apncmd.c_str());
          muxtx(m_mux_channel_DATA,apncmd.c_str());
          }
        }
      if (m_state1_userdata == 2)
        return NetMode; // PPP Connection is ready to be started
      else if (m_state1_userdata == 99)
        return NetLoss;
      else if (m_state1_userdata == 100)
        {
        ESP_LOGW(TAG, "NetStart: unresolvable error, performing modem power cycle");
        return PowerOffOn;
        }
      break;

    case NetLoss:
      break;

    case NetHold:
      if ((m_mux != NULL)&&(m_state1_ticker>5)&&((m_state1_ticker % 30) == 0))
        { m_driver->StatusPoller(); }
      break;

    case NetSleep:
      if (m_powermode == On) return NetWait;
      if (m_powermode != Sleep) return PoweringOn;
      if ((m_mux != NULL)&&(m_state1_ticker>5)&&((m_state1_ticker % 30) == 0))
        { m_driver->StatusPoller(); }
      break;

    case NetMode:
      if (m_powermode == Sleep)
        {
        // Need to shutdown ppp, and get back to NetSleep mode
        return NetSleep;
        }
      if (m_netreg < Registered)
        {
        // We've lost the network connection
        ESP_LOGW(TAG, "Lost network connection (NetworkRegistration in NetMode)");
        return NetLoss;
        }
      if (m_state1_userdata == 99)
        {
        // We've lost the network connection
        ESP_LOGW(TAG, "Lost network connection (+PPP disconnect in NetMode)");
        return NetLoss;
        }
      if (m_ppp != NULL && m_ppp->m_connected)
        {
        m_netmode_ppp_wait = 0;
        s_netloss_retries = 0;
        }
      else if (++m_netmode_ppp_wait >= 90)
        {
        ESP_LOGW(TAG, "PPP failed to connect in NetMode for %ds -> NetLoss", m_netmode_ppp_wait);
        return NetLoss;
        }
      if ((m_mux != NULL)&&(m_state1_ticker>5)&&((m_state1_ticker % 30) == 0))
        {
        if (!m_ota_flashing)
          { m_driver->StatusPoller(); }
        }
      break;

    case NetDeepSleep:
      if (m_powermode != DeepSleep) return PoweringOn;
      break;

    case PoweringOff:
      break;

    case PoweredOff:
      break;

    case Development:
      break;

    default:
      break;
    }

  return None;
  }

bool modem::StandardIncomingHandler(int channel, OvmsBuffer* buf)
  {
  bool result = false;

  while (buf->HasLine() >= 0)
    {
    StandardLineHandler(channel, buf, buf->ReadLine());
    result = true;
    }
  return result;
  }

static bool IsAtResponseOrUrc(const std::string& s)
  {
  if (s == "OK" || s == "ERROR" || s == "RING" || s == "NO CARRIER" ||
      s == "BUSY" || s == "NO DIALTONE" || s == "NO ANSWER" ||
      s == "RDY" || s == "Call Ready" || s == "SMS Ready" || s == "PB DONE" ||
      s == "AT" || startsWith(s, "AT+") || startsWith(s, "ATE") ||
      startsWith(s, "ATD") || startsWith(s, "CONNECT") || startsWith(s, "$G"))
    {
    return true;
    }
  if (s.size() >= 4 && s[0] == '+')
    {
    size_t i = 1;
    while (i < s.size() && std::isupper((unsigned char)s[i]))
      ++i;
    if (i >= 3 && i < s.size() && (s[i] == ':' || s[i] == ' '))
      return true;
    }
  return false;
  }

bool modem::IsDuplicateSms(const std::string& sender, const std::string& timestamp, const std::string& text)
  {
  std::string norm_text = text;
  while (!norm_text.empty() && (norm_text.back() == '\n' || norm_text.back() == '\r'))
    norm_text.pop_back();

  uint32_t now = monotonictime;
  OvmsMutexLock lock(&m_sms_dedup_mutex);

  while (!m_recent_sms.empty() && (now - m_recent_sms.front().seen_at) > 120)
    m_recent_sms.pop_front();

  for (size_t i = 0; i < m_recent_sms.size(); ++i)
    {
    if (m_recent_sms[i].sender == sender &&
        m_recent_sms[i].timestamp == timestamp &&
        m_recent_sms[i].text == norm_text)
      {
      return true;
      }
    }

  if (m_recent_sms.size() >= 16)
    m_recent_sms.pop_front();
  SmsDedupEntry entry;
  entry.sender = sender;
  entry.timestamp = timestamp;
  entry.text = norm_text;
  entry.seen_at = now;
  m_recent_sms.push_back(entry);
  return false;
  }

static std::string FormatSmsTimestamp(const std::string& scts)
  {
  int yy = 0, MM = 0, dd = 0, hh = 0, mm = 0, ss = 0;
  if (sscanf(scts.c_str(), "%2d/%2d/%2d,%2d:%2d:%2d", &yy, &MM, &dd, &hh, &mm, &ss) != 6)
    return scts;
  if (yy < 0 || yy > 99 || MM < 1 || MM > 12 || dd < 1 || dd > 31 ||
      hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59)
    return scts;

  size_t comma = scts.find(',');
  if (comma == std::string::npos)
    return scts;
  size_t tz_pos = scts.find_first_of("+-", comma);
  if (tz_pos == std::string::npos || tz_pos + 2 >= scts.length())
    return scts;

  int quarters = atoi(scts.substr(tz_pos + 1, 2).c_str());
  if (scts[tz_pos] == '-')
    quarters = -quarters;
  if (quarters < -48 || quarters > 56)
    return scts;

  int year = (yy >= 70) ? (1900 + yy) : (2000 + yy);
  unsigned long jd = dd - 32075 + 1461L * (year + 4800 + (MM - 14) / 12) / 4
                     + 367 * (MM - 2 - (MM - 14) / 12 * 12) / 12
                     - 3 * ((year + 4900 + (MM - 14) / 12) / 100) / 4;
  int64_t scts_sec = (int64_t)(jd - 2440588L) * 86400L + (hh * 3600) + (mm * 60) + ss;
  int64_t utc_sec = scts_sec - (quarters * 15 * 60);

  time_t rawtime = (time_t)utc_sec;
  struct tm timeinfo;
  struct tm* tmu = localtime_r(&rawtime, &timeinfo);
  if (!tmu)
    return scts;

  char tb[32];
  if (strftime(tb, sizeof(tb), "%Y-%m-%d %H:%M:%S", tmu) == 0)
    return scts;

  char zbuf[16];
  char out[64];
  if (strftime(zbuf, sizeof(zbuf), "%Z", tmu) > 0 && strcmp(zbuf, "UTC") != 0 && zbuf[0] != '\0')
    snprintf(out, sizeof(out), "%s %s", tb, zbuf);
  else if (strftime(zbuf, sizeof(zbuf), "%z", tmu) > 0 && strcmp(zbuf, "+0000") != 0)
    {
    if (strlen(zbuf) == 5 && strcmp(zbuf + 3, "00") == 0)
      snprintf(out, sizeof(out), "%s (UTC%.3s)", tb, zbuf);
    else if (strlen(zbuf) == 5)
      snprintf(out, sizeof(out), "%s (UTC%.3s:%s)", tb, zbuf, zbuf + 3);
    else
      snprintf(out, sizeof(out), "%s (UTC%s)", tb, zbuf);
    }
  else
    snprintf(out, sizeof(out), "%s UTC", tb);

  return std::string(out);
  }

void modem::ProcessReceivedSms(const std::string& sender, const std::string& timestamp, int coding, std::string data, const std::string& raw_sms)
  {
  std::string local_ts = FormatSmsTimestamp(timestamp);
  ESP_LOGI(TAG, "SMS received from %s (%s) (%d bytes)", sender.c_str(), local_ts.c_str(), (int)data.size());
  if (!MyConfig.GetParamValueBool("modem", "enable.sms"))
    {
    ESP_LOGI(TAG, "SMS processing disabled by user");
    return;
    }

  // Check data coding scheme:
  if ((coding & 15) >= 8 && (coding & 15) <= 11)
    {
    // data is hex encoded UCS-2 (UTF-16 subset), decode & convert to UTF-8:
    size_t hexend = data.find_first_not_of("0123456789ABCDEFabcdef", 0);
    std::u16string u16 = hexdecode_u16(data.substr(0, hexend));
    data = std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t>{}.to_bytes(u16);
    }

  if (IsDuplicateSms(sender, timestamp, data))
    {
    ESP_LOGI(TAG, "Duplicate SMS from %s (%s) ignored", sender.c_str(), local_ts.c_str());
    return;
    }

  if (!MySms.HandleIncomingSms(sender, local_ts, data))
    {
    // Forward non-command SMS to system & user:
    ESP_LOGI(TAG, "SMS from %s (%s): %s", sender.c_str(), local_ts.c_str(), data.c_str());
    MyEvents.SignalEvent("system.modem.received.sms", (void*)raw_sms.c_str(), raw_sms.size() + 1);
    MyNotify.NotifyStringf("info", "modem.received.sms", "SMS From: %s\nDate: %s\n\n%s",
      sender.c_str(), local_ts.c_str(), data.c_str());
    }
  }

void modem::FlushUnfinishedSms()
  {
  if (m_line_unfinished < 0 || m_line_buffer.compare(0, 6, "+CMT: ") != 0)
    return;

  size_t eoh = m_line_buffer.find('\n');
  if (eoh == string::npos)
    {
    m_line_unfinished = -1;
    m_line_unfinished_ticks = 0;
    m_line_buffer.clear();
    return;
    }

  std::string header = m_line_buffer.substr(6, eoh - 6);
  std::vector<std::string> smsinfo = readCSVRow(header);
  if (smsinfo.size() >= 3 && smsinfo.size() < 10)
    {
    std::string data = m_line_buffer.substr(eoh + 1);
    while (!data.empty() && (data.back() == '\n' || data.back() == '\r'))
      data.pop_back();
    ProcessReceivedSms(smsinfo[0], smsinfo[2], 0, data, m_line_buffer);
    }
  else
    {
    ESP_LOGW(TAG, "Incomplete +CMT SMS timed out, discarding");
    }

  m_line_unfinished = -1;
  m_line_unfinished_ticks = 0;
  m_line_buffer.clear();
  }

void modem::ScheduleSmsPollRetry()
  {
  if (m_sms_poll_retries < 3)
    {
    m_sms_poll_retries++;
    m_sms_poll_retry_ticks = 5;
    }
  }

bool modem::SendSmsAtCommand(const std::string& at_cmd, std::string& output, int timeout_ms)
  {
  if (m_powermode != On && m_powermode != Devel)
    return false;

  OvmsMutexLock lock(&m_cmd_mutex, 3000);
  if (!lock.IsLocked())
    return false;

  m_cmd_output.clear();
  m_cmd_running = true;

  if (!txcmd(at_cmd.c_str(), at_cmd.length()))
    {
    m_cmd_running = false;
    m_cmd_output.clear();
    return false;
    }

  bool done = m_cmd_done.Take(pdMS_TO_TICKS(timeout_ms));
  m_cmd_running = false;
  output = m_cmd_output;
  m_cmd_output.clear();
  return done;
  }

void modem::SmsPollTaskEntry(void* pvParameters)
  {
  modem* me = (modem*)pvParameters;
  me->PollStoredSmsTask();
  me->m_sms_poll_task_running = false;
  vTaskDelete(NULL);
  }

void modem::RequestPollStoredSms()
  {
  if (m_sms_poll_task_running)
    return;
  m_sms_poll_task_running = true;
  TaskHandle_t task = NULL;
  if (xTaskCreatePinnedToCore(SmsPollTaskEntry, "OVMS SMS Poll", 4096, this,
      CONFIG_OVMS_SYS_COMMAND_PRIORITY, &task, CORE(1)) != pdPASS)
    {
    m_sms_poll_task_running = false;
    ESP_LOGE(TAG, "Failed to create SMS poll task");
    return;
    }
  AddTaskToMap(task);
  }

void modem::PollStoredSmsTask()
  {
  if (!MyConfig.GetParamValueBool("modem", "enable.sms"))
    return;
  if (m_mux == NULL || !m_mux->IsMuxUp() || !m_mux->IsChannelOpen(m_mux_channel_CMD))
    return;

  std::string out;
  if (!SendSmsAtCommand("AT+CMGF=1;+CSDH=1\r\n", out, 5000) ||
      out.find("ERROR") != std::string::npos)
    {
    ESP_LOGW(TAG, "Failed to prepare stored SMS read (CMGF/CSDH): %s", out.c_str());
    ScheduleSmsPollRetry();
    return;
    }

  std::string cnmi_out;
  if (!SendSmsAtCommand("AT+CNMI=1,2,0,0,0\r\n", cnmi_out, 5000) ||
      cnmi_out.find("ERROR") != std::string::npos)
    {
    ESP_LOGD(TAG, "CNMI setup returned: %s", cnmi_out.c_str());
    }

  out.clear();
  if (!SendSmsAtCommand("AT+CMGL=\"ALL\"\r\n", out, 7000) ||
      out.find("+CMS ERROR") != std::string::npos ||
      out.find("+CME ERROR") != std::string::npos)
    {
    ESP_LOGW(TAG, "Failed to read stored SMS (AT+CMGL): %s", out.c_str());
    ScheduleSmsPollRetry();
    return;
    }

  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos < out.size())
    {
    size_t nl = out.find('\n', pos);
    std::string l = (nl == std::string::npos) ? out.substr(pos) : out.substr(pos, nl - pos);
    if (!l.empty() && l.back() == '\r')
      l.pop_back();
    lines.push_back(l);
    if (nl == std::string::npos)
      break;
    pos = nl + 1;
    }

  struct StoredSmsItem
    {
    int index;
    int coding;
    std::string sender;
    std::string timestamp;
    std::string text;
    };
  std::vector<StoredSmsItem> items;

  for (size_t i = 0; i < lines.size(); ++i)
    {
    if (lines[i].compare(0, 7, "+CMGL: ") != 0)
      continue;
    std::vector<std::string> fields = readCSVRow(lines[i].substr(7));
    if (fields.size() < 5)
      continue;

    int index = atoi(fields[0].c_str());
    const std::string& stat = fields[1];
    bool is_received = (stat.compare(0, 3, "REC") == 0 || stat == "0" || stat == "1");
    int coding = 0;
    bool has_length = false;
    int length = -1;
    if (fields.size() >= 12)
      {
      // With AT+CSDH=1 (3GPP TS 27.005):
      // +CMGL: <index>,<stat>,<oa/da>,<alpha>,<scts>,<tooa/toda>,<fo>,<pid>,<dcs>,<sca>,<tosca>,<length>
      coding = atoi(fields[8].c_str());
      if (!fields[11].empty())
        {
        has_length = true;
        length = atoi(fields[11].c_str());
        }
      }
    else if (fields.size() == 7 && !fields[6].empty())
      {
      has_length = true;
      length = atoi(fields[6].c_str());
      }
    bool is_ucs2 = ((coding & 15) >= 8 && (coding & 15) <= 11);

    std::string body;
    size_t j = i + 1;
    while (j < lines.size())
      {
      if (!is_ucs2 && has_length && length >= 0 && (int)body.size() >= length)
        break;
      if (lines[j].compare(0, 7, "+CMGL: ") == 0)
        break;
      if ((lines[j] == "OK" || lines[j] == "ERROR" ||
           startsWith(lines[j], "+CMS ERROR") || startsWith(lines[j], "+CME ERROR")) &&
          j + 1 == lines.size())
        break;
      if (!body.empty())
        body.push_back('\n');
      body.append(lines[j]);
      ++j;
      }
    i = j - 1;

    if (!is_received || index < 0)
      continue;
    if (!is_ucs2 && has_length && length >= 0 && (int)body.size() > length)
      body.resize((size_t)length);

    StoredSmsItem item;
    item.index = index;
    item.coding = coding;
    item.sender = fields[2];
    item.timestamp = fields[4];
    item.text = body;
    items.push_back(item);
    }

  if (items.empty())
    return;

  ESP_LOGI(TAG, "Found %u stored SMS in modem/SIM", (unsigned)items.size());
  for (size_t i = 0; i < items.size(); ++i)
    {
    char delcmd[32];
    snprintf(delcmd, sizeof(delcmd), "AT+CMGD=%d\r\n", items[i].index);
    std::string delout;
    if (!SendSmsAtCommand(delcmd, delout, 5000) || delout.find("ERROR") != std::string::npos)
      ESP_LOGW(TAG, "Failed to delete stored SMS #%d: %s", items[i].index, delout.c_str());

    std::string raw_sms = "+CMT: \"" + items[i].sender + "\",\"\",\"" + items[i].timestamp + "\"\n" + items[i].text;
    ProcessReceivedSms(items[i].sender, items[i].timestamp, items[i].coding, items[i].text, raw_sms);
    }
  }

void modem::StandardLineHandler(int channel, OvmsBuffer* buf, std::string line)
  {
  if (line.length() == 0)
    return;

  if ((m_cmd_running)&&(channel == m_mux_channel_CMD))
    {
    m_cmd_output.append(line);
    m_cmd_output.append("\n");
    if (line == "OK" || line == "ERROR" || startsWith(line, "+CME ERROR") || startsWith(line, "+CMS ERROR"))
      {
      m_cmd_running = false;
      m_cmd_done.Give();
      }
    }

  // If accumulating a 3-field pre-CSDH=1 +CMT: SMS (no length) and a new AT response/URC arrives,
  // flush the accumulated SMS first so the URC/response is processed independently:
  if (m_line_unfinished == channel && m_line_buffer.compare(0, 6, "+CMT: ") == 0)
    {
    size_t eoh = m_line_buffer.find('\n');
    if (eoh != string::npos && eoh + 1 < m_line_buffer.size() && IsAtResponseOrUrc(line))
      {
      std::vector<std::string> hdr = readCSVRow(m_line_buffer.substr(6, eoh - 6));
      if (hdr.size() >= 3 && hdr.size() < 10)
        {
        FlushUnfinishedSms();
        }
      }
    }

  // expecting continuation of previous line?
  if (m_line_unfinished == channel)
    {
    m_line_buffer += line;
    m_line_buffer += "\n";
    m_line_unfinished_ticks = 0;
    if (m_line_buffer.length() > 1000)
      {
      ESP_LOGE(TAG, "rx line buffer grown too long, discarding");
      m_line_buffer.clear();
      m_line_unfinished = -1;
      m_line_unfinished_ticks = 0;
      return;
      }
    line = m_line_buffer;
    }

  if (line.compare(0, 2, "$G") == 0 || line.compare(0, 12, "+CGNSSINFO: ") == 0 )
    {
    // GPS NMEA URC:
    if (m_nmea) m_nmea->IncomingLine(line);
    return;
    }

  // Log incoming data other than GPS NMEA
  ESP_LOGD(TAG, "mux-rx-line #%d (%d/%d): %s", channel, line.length(), buf->UsedSpace(), line.c_str());

  if ((line.compare(0, 7, "CONNECT") == 0)&&(m_state1 == NetStart)&&(m_state1_userdata == 1))
    {
    ESP_LOGI(TAG, "PPP Connection is ready to start");
    m_state1_userdata = 2;
    }
  else if ((line.compare(0, 5, "ERROR") == 0)&&(m_state1 == NetStart)&&(m_state1_userdata == 1))
    {
    ESP_LOGI(TAG, "PPP Connection init error");
    m_state1_userdata = 100;
    }
  else if ((line.compare(0, 19, "+PPPD: DISCONNECTED") == 0)&&((m_state1 == NetStart)||(m_state1 == NetMode)))
    {
    ESP_LOGI(TAG, "PPP Connection disconnected");
    m_state1_userdata = 99;
    }
  else if (line.compare(0, 8, "+ICCID: ") == 0)
    {
    StandardMetrics.ms_m_net_mdm_iccid->SetValue(line.substr(8));
    }
  else if (line.compare(0, 7, "+CGMR: ") == 0)
    {
    StandardMetrics.ms_m_net_mdm_model->SetValue(line.substr(7));
    }
  else if (line.compare(0, 6, "+CSQ: ") == 0)
    {
    SetSignalQuality(atoi(line.substr(6).c_str()));
    }
  else if (line.compare(0, 7, "+CREG: ") == 0)
    {
    size_t qp = line.find(',');
    int creg;
    network_registration_t nreg = Unknown;
    if (qp != string::npos)
      creg = atoi(line.substr(qp+1,1).c_str());
    else
      creg = atoi(line.substr(7,1).c_str());
    switch (creg)
      {
      case 0: case 4: nreg = NotRegistered; break;
      case 1:         nreg = RegisteredHome; break;
      case 2:         nreg = Searching; break;
      case 3:         nreg = DeniedRegistration; break;
      case 5:         nreg = RegisteredRoaming; break;
      default:        break;
      }
    SetNetworkRegistration(NRT_GSM, nreg);
    }
  else if (line.compare(0, 8, "+CGREG: ") == 0)
    {
    size_t qp = line.find(',');
    int creg;
    network_registration_t nreg = Unknown;
    if (qp != string::npos)
      creg = atoi(line.substr(qp+1,1).c_str());
    else
      creg = atoi(line.substr(7,1).c_str());
    switch (creg)
      {
      case 0: case 4: nreg = NotRegistered; break;
      case 1:         nreg = RegisteredHome; break;
      case 2:         nreg = Searching; break;
      case 3:         nreg = DeniedRegistration; break;
      case 5:         nreg = RegisteredRoaming; break;
      default:        break;
      }
    SetNetworkRegistration(NRT_GPRS, nreg);
    }
  else if (line.compare(0, 8, "+CEREG: ") == 0)
    {
    size_t qp = line.find(',');
    int creg;
    network_registration_t nreg = Unknown;
    if (qp != string::npos)
      creg = atoi(line.substr(qp+1,1).c_str());
    else
      creg = atoi(line.substr(7,1).c_str());
    switch (creg)
      {
      case 0: case 4: nreg = NotRegistered; break;
      case 1:         nreg = RegisteredHome; break;
      case 2:         nreg = Searching; break;
      case 3:         nreg = DeniedRegistration; break;
      case 5:         nreg = RegisteredRoaming; break;
      case 6:         nreg = RegisteredHomeSMS; break;
      case 7:         nreg = RegisteredRoamingSMS; break;
      case 8:         nreg = RegisteredEmergencyServices; break;
      default:        break;
      }
    SetNetworkRegistration(NRT_EPS, nreg);
    }
  else if (line.compare(0, 7, "+CPSI: ") == 0)
    {
    size_t qp = line.find(',');
    if (qp != string::npos)
      { qp = line.find(',',qp+1); }
    if (qp != string::npos)
      {
      std::string netmode = line.substr(7,qp-7);
      if (StandardMetrics.ms_m_net_mdm_mode->SetValue(netmode))
        {
        ESP_LOGI(TAG, "Network Mode: %s", netmode.c_str());
        }
      }
    }
  else if (line.compare(0, 7, "+COPS: ") == 0)
    {
    size_t qp = line.find('"');
    if (qp != string::npos)
      {
      size_t qp2 = line.find('"',qp+1);
      if (qp2 != string::npos)
        {
        SetProvider(line.substr(qp+1,qp2-qp-1));
        }
      }
    }
  else if (line.compare(0, 7, "+CCLK: ") == 0)
    {
    // Format: +CCLK: "yy/MM/dd,hh:mm:ss±zz"
    // e.g. +CCLK: "24/11/02,16:45:00+08"
    // zz is timezone offset from GMT in 15-minute quarters
    size_t q1 = line.find('"');
    if (q1 != string::npos)
      {
      size_t q2 = line.find('"', q1 + 1);
      if (q2 != string::npos && q2 >= q1 + 18)
        {
        std::string ts = line.substr(q1 + 1, q2 - q1 - 1);
        size_t comma = ts.find(',');
        if (comma != string::npos)
          {
          size_t tz_pos = ts.find_first_of("+-", comma);
          if (tz_pos != string::npos && tz_pos + 2 < ts.length())
            {
            char sign = ts[tz_pos];
            int quarters = atoi(ts.substr(tz_pos + 1, 2).c_str());
            if (sign == '-') quarters = -quarters;

            int yy=0, MM=0, dd=0, hh=0, mm=0, ss=0;
            if (sscanf(ts.c_str(), "%2d/%2d/%2d,%2d:%2d:%2d", &yy, &MM, &dd, &hh, &mm, &ss) == 6)
              {
              if (yy >= 20 && yy < 80 && MM >= 1 && MM <= 12 && dd >= 1 && dd <= 31)
                {
                SetAutoTimezone(quarters);
                if (m_gsmtime_enabled)
                  {
                  int year = 2000 + yy;
                  unsigned long jd = dd-32075+1461L*(year+4800+(MM-14)/12)/4+367*(MM-2-(MM-14)/12*12)/12-3*((year+4900+(MM-14)/12)/100)/4;
                  int64_t local_sec = (int64_t)(jd - 2440588L) * 86400L + (hh * 3600) + (mm * 60) + ss;
                  int64_t utc_sec = local_sec - (quarters * 15 * 60);
                  MyTime.Set(TAG, 3, true, (time_t)utc_sec);
                  }
                }
              }
            }
          }
        }
      }
    }
  else if (line.compare(0, 7, "+CTZV: ") == 0 || line.compare(0, 8, "+CTZEU: ") == 0)
    {
    // Format: +CTZV: <tz> or +CTZEU: <tz>,<dst>
    size_t start = line.find_first_of("+-");
    if (start != string::npos && start + 2 < line.length())
      {
      char sign = line[start];
      int quarters = atoi(line.substr(start + 1, 2).c_str());
      if (sign == '-') quarters = -quarters;
      SetAutoTimezone(quarters);
      }
    }

  // SMS received (URC):
  else if (line.compare(0, 6, "+CMT: ") == 0)
    {
    // Format depending on the modem state:
    //  Before modem init (+CSDH=1):
    //    +CMT: <oa>,[<alpha>],<scts>   !! no length !!
    //    <CR><LF><data>
    //    Flushed on next AT response/URC or after a 1-2s idle timeout;
    //    stored SMS are also read via AT+CMGL="ALL" after MUX init.
    //  After modem init:
    //    +CMT: <oa>,[<alpha>],<scts>[,<tooa>,<fo>,<pid>,<dcs>,<sca>,<tosca>,<length>]
    //    <CR><LF><data>
    // <oa> = Originating Address (sender phone number / ID)
    // <scts> = Service Center Time Stamp
    // <dcs> = Data Coding Scheme: 0=default 7bit, 8=UCS-2 (UTF-16) (do we need more?)
    // <length> = Bytes in SMS text, with line breaks counting as 1 byte
    // <data> may come on multiple lines

    std::string header, data;
    size_t eoh = line.find('\n');
    if (eoh == string::npos)
      {
      header = line.substr(6);
      }
    else
      {
      header = line.substr(6, eoh-6);
      data = line.substr(eoh+1);
      }

    std::vector<std::string> smsinfo = readCSVRow(header);
    if (smsinfo.size() == 10)
      {
      std::string sender = smsinfo[0];
      std::string timestamp = smsinfo[2];
      int coding = atoi(smsinfo[6].c_str());
      int length = atoi(smsinfo[9].c_str());
      if (data.size() < length)
        {
        // SMS text not yet complete, continue reading:
        ESP_LOGD(TAG, "SMS received from %s, read %d/%d bytes", sender.c_str(), data.size(), length);
        if (m_line_unfinished < 0)
          {
          m_line_unfinished = channel;
          m_line_unfinished_ticks = 0;
          m_line_buffer = line;
          m_line_buffer += "\n";
          }
        }
      else
        {
        // SMS text complete, process:
        std::string raw_sms = m_line_buffer.empty() ? line : m_line_buffer;
        ProcessReceivedSms(sender, timestamp, coding, data, raw_sms);
        m_line_unfinished = -1;
        m_line_unfinished_ticks = 0;
        m_line_buffer.clear();
        }
      }
    else if (smsinfo.size() >= 3 && smsinfo.size() < 10)
      {
      // Pre-CSDH=1 format: +CMT: <oa>,[<alpha>],<scts> (no length)
      // Buffer header + body line(s); flushed on next AT response/URC or 1-2s timeout.
      if (m_line_unfinished < 0)
        {
        m_line_unfinished = channel;
        m_line_unfinished_ticks = 0;
        m_line_buffer = line;
        m_line_buffer += "\n";
        }
      }
    else
      {
      ESP_LOGW(TAG, "SMS received: malformed/unsupported header: %s", line.c_str());
      m_line_unfinished = -1;
      m_line_unfinished_ticks = 0;
      m_line_buffer.clear();
      }
    }

  // SMS stored in SIM/modem memory notification (URC):
  else if (line.compare(0, 7, "+CMTI: ") == 0)
    {
    ESP_LOGI(TAG, "SMS stored notification received: %s", line.c_str());
    m_sms_poll_pending = true;
    m_sms_poll_retries = 0;
    }

  // SIM card PIN ready:
  else if (line.compare(0, 12, "+CPIN: READY") == 0)
    {
    m_pincode_required = false;
    m_sms_poll_pending = true;
    }

  // SIM card PIN code required:
  else if (line.compare(0, 14, "+CPIN: SIM PIN") == 0)
    {
    ESP_LOGI(TAG,"SIM card PIN code required");
    m_pincode_required=true;
    std::string pincode = MyConfig.GetParamValue("modem", "pincode");
    if (!MyConfig.GetParamValueBool("modem","wrongpincode"))
      {
      if (pincode != "")
        {
        ESP_LOGI(TAG,"Using PIN code \"%s\"",pincode.c_str());
        std::string at = "AT+CPIN=\"";
        at.append(pincode);
        at.append("\"\r\n");
        tx(at.c_str());
        }
      else
        {
        ESP_LOGE(TAG,"SIM card PIN code not set!");
        MyEvents.SignalEvent("system.modem.pincode_not_set", NULL);
        MyNotify.NotifyString("alert", "modem.no_pincode", "No PIN code for SIM card configured!");
        }
      } else
      {
      ESP_LOGW(TAG,"Wrong PIN code (%s) previously entered.. Will not re-enter until changed!", pincode.c_str());
      MyNotify.NotifyStringf("alert", "modem.wrongpincode", "Wrong pin code (%s) previously entered! Did not re-enter it..",pincode.c_str());
      }
    }
  else if (line.compare(0, 30, "+CME ERROR: incorrect password") == 0)
    {
    std::string pincode = MyConfig.GetParamValue("modem", "pincode");
    ESP_LOGE(TAG,"Wrong PIN code entered!");
    MyEvents.SignalEvent("system.modem.wrongpingcode", NULL);
    MyNotify.NotifyStringf("alert", "modem.wrongpincode", "Wrong pin code (%s) entered!", pincode.c_str());
    MyConfig.SetParamValueBool("modem","wrongpincode",true);
    }
  else if (line.compare(0, 28, "+CME ERROR: SIM not inserted") == 0)
    {
    ESP_LOGE(TAG,"SIM not inserted!");
    MyEvents.SignalEvent("system.modem.simnotinserted", NULL);
    StandardMetrics.ms_m_net_mdm_iccid->SetValue(line.substr(12));
    }

  // MMI/USSD response (URC):
  //  sent on all free channels or only on POLL, so we only process m_mux_channel_POLL
  else if (channel == m_mux_channel_POLL && line.compare(0, 7, "+CUSD: ") == 0)
    {
    // Format: +CUSD: 0,"…msg…",15
    // The message string may contain CR/LF so can come on multiple lines, with unknown length
    size_t q1 = line.find('"');
    size_t q2 = line.find_last_of('"');
    if (q1 == string::npos || q2 == q1)
      {
      // check again after adding next line:
      if (m_line_unfinished < 0)
        {
        m_line_unfinished = channel;
        m_line_buffer = line;
        m_line_buffer += "\n";
        }
      }
    else
      {
      // complete, process:
      m_line_buffer = line.substr(q1+1, q2-q1-1);
      ESP_LOGI(TAG, "USSD received: %s", m_line_buffer.c_str());
      MyEvents.SignalEvent("system.modem.received.ussd", (void*)m_line_buffer.c_str(),m_line_buffer.size()+1);
      MyNotify.NotifyStringf("info", "modem.received.ussd", "USSD:\n\n%s", m_line_buffer.c_str());
      m_line_unfinished = -1;
      m_line_buffer.clear();
      }
    }
  else if (line.compare(0, 11, "+CGNSSPWR: ") == 0)
    {
    m_gps_hot_start = line.find("(1,1)") < std::string::npos || line.find("(0,1)") < std::string::npos;
    ESP_LOGV(TAG, "GPS hot start : %s ", m_gps_hot_start ? "OK" : "not supported");
    }
  }

bool modem::IdentifyModel()
  {
  while (m_buffer.HasLine() >= 0)
    {
    std::string line = m_buffer.ReadLine();

    for (OvmsCellularModemFactory::map_modemdriver_t::iterator k=MyCellularModemFactory.m_drivermap.begin();
         k!=MyCellularModemFactory.m_drivermap.end();
         ++k)
      {
      if (line.find(k->first) != string::npos)
        {
        ESP_LOGI(TAG, "Identified cellular modem: %s/%s", k->first,k->second.name );
        SetCellularModemDriver(k->first);
        return true;
        }
      }
    }
  return false;
  }

////////////////////////////////////////////////////////////////////////////////
// Modem API functionality

void modem::tx(uint8_t* data, size_t size)
  {
  if (!m_task) return; // Quick exit if not task (we are stopped)

  if (m_state1 == Development)
    { DevelopmentHexDump("tx", (const char*)data, size); }

  uart_write_bytes(m_uartnum, (const char*)data, size);
  }

void modem::tx(const char* data, ssize_t size)
  {
  if (!m_task) return; // Quick exit if not task (we are stopped)
  if (size == -1) size = strlen(data);

  if (m_state1 == Development)
    { DevelopmentHexDump("tx", data, size); }

  if (size > 0)
    ESP_LOGD(TAG, "tx-cmd: %s", data);

  uart_write_bytes(m_uartnum, data, size);
  }

void modem::muxtx(int channel, uint8_t* data, size_t size)
  {
  if (!m_task) return; // Quick exit if not task (we are stopped)

  if (m_state1 == Development)
    { DevelopmentHexDump("mux-tx", (const char*)data, size); }

  if (m_mux != NULL)
    { m_mux->tx(channel, data, size); }
  else
    { ESP_LOGE(TAG, "Attempt to transmit on a mux not running"); }
  }

void modem::muxtx(int channel, const char* data, ssize_t size)
  {
  if (!m_task) return; // Quick exit if not task (we are stopped)
  if (size == -1) size = strlen(data);

  if (size > 0 && (channel == m_mux_channel_POLL || channel == m_mux_channel_CMD || channel == m_mux_channel_NMEA))
    ESP_LOGD(TAG, "mux-tx #%d: %s", channel, data);

  if (m_state1 == Development)
    { DevelopmentHexDump("mux-tx", data, size); }

  if (m_mux != NULL)
    { m_mux->tx(channel, (uint8_t*)data, size); }
  else
    { ESP_LOGE(TAG, "Attempt to transmit on a mux not running"); }
  }

bool modem::txcmd(const char* data, ssize_t size)
  {
  if (!m_task) return false; // Quick exit if not task (we are stopped)
  if (size == -1) size = strlen(data);
  if (size <= 0) return false;

  if ((m_mux == NULL)||(m_mux->m_state == GsmMux::DlciClosed))
    {
    if (m_state1 == Development)
      { DevelopmentHexDump("tx-cmd", (const char*)data, size); }

    ESP_LOGD(TAG, "txcmd: %s", data);

    tx((uint8_t*)data, size);
    return true;
    }
  else if ((m_mux != NULL)&&(m_mux->IsChannelOpen(m_mux_channel_CMD)))
    {
    if (m_state1 == Development)
      { DevelopmentHexDump("mux-tx-cmd", (const char*)data, size); }

    ESP_LOGD(TAG, "mux-tx-cmd #%d: %s", m_mux_channel_CMD, data);

    m_mux->tx(m_mux_channel_CMD, (uint8_t*)data, size);
    return true;
    }
  else
    return false;
  }

////////////////////////////////////////////////////////////////////////////////
// High level API functions

void modem::StartTask()
  {
  if (!m_task)
    {
    ESP_LOGV(TAG, "Starting modem task");
    xTaskCreatePinnedToCore(MODEM_task, "OVMS Cellular", CONFIG_OVMS_HW_CELLULAR_MODEM_STACK_SIZE, (void*)this, 20, (TaskHandle_t*)&m_task, CORE(0));
    }
  }

void modem::StopTask()
  {
  if (m_task)
    {
    ESP_LOGV(TAG, "Stopping modem task (and waiting for completion)");
    modem_or_uart_event_t ev;
    ev.event.type = SHUTDOWN;
    xQueueSend(m_queue, &ev, portMAX_DELAY);
    while (m_queue)
      vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGV(TAG, "Modem task has stopped");
    }
  }

bool modem::StartNMEA()
  {
  OvmsMutexLock lock(&m_gps_mutex);
  if (m_nmea == NULL)
    {
    if (!m_mux || !m_driver)
      {
      ESP_LOGE(TAG, "StartNMEA failed: MUX or driver not available");
      }
    else
      {
      ESP_LOGV(TAG, "Starting NMEA");
      m_nmea = new GsmNMEA(m_mux, m_mux_channel_NMEA);
      m_nmea->Startup();
      m_driver->StartupNMEA();
      MyEvents.SignalEvent("system.modem.gpsstart", NULL);
      }
    }
  return (m_nmea != NULL);
  }

void modem::StopNMEA()
  {
  OvmsMutexLock lock(&m_gps_mutex);
  if (m_nmea != NULL)
    {
    if (!m_mux || !m_driver)
      {
      ESP_LOGE(TAG, "StopNMEA failed: MUX or driver not available");
      }
    else
      {
      ESP_LOGV(TAG, "Stopping NMEA");
      m_driver->ShutdownNMEA();
      m_nmea->Shutdown();
      delete m_nmea;
      m_nmea = NULL;
      MyEvents.SignalEvent("system.modem.gpsstop", NULL);
      }
    }
  }

void modem::StartMux()
  {
  if (m_mux != NULL)
    {
    ESP_LOGW(TAG, "StartMux: stale MUX detected, tearing down before restart");
    StopPPP();
    StopNMEA();
    StopMux();
    }
  OvmsMutexLock lock(&m_mux_mutex);
  if (m_mux == NULL)
    {
    ESP_LOGV(TAG, "Starting MUX");
    m_mux = new GsmMux(this, m_mux_channels);
    m_mux->Startup();
    }
  }

void modem::StopMux()
  {
  OvmsMutexLock lock(&m_mux_mutex);
  if (m_mux != NULL)
    {
    ESP_LOGV(TAG, "Stopping MUX");
    // shut down MUX users:
    StopNMEA();
    StopPPP();
    if (m_ppp)
      {
      // as the PPP driver is now kept running, make sure it doesn't hold
      // a dangling reference to the deleted MUX driver:
      m_ppp->DeInitialise();
      }
    // shut down & delete MUX driver:
    m_mux->Shutdown();
    delete m_mux;
    m_mux = NULL;
    }
  }

void modem::StartPPP()
  {
  if (m_ppp == NULL)
    {
    ESP_LOGV(TAG, "Launching PPP");
    m_ppp = new GsmPPPOS(this);
    }
  ESP_LOGV(TAG, "Starting PPP");
  m_ppp->Initialise(m_mux, m_mux_channel_DATA);
  m_ppp->Startup();
  }

void modem::StopPPP()
  {
  if (m_ppp != NULL && !m_ppp->m_shutdown)
    {
    ESP_LOGV(TAG, "Stopping PPP");
    m_ppp->Shutdown(true);
    }
  }

void modem::SetCellularModemDriver(const char* ModelType)
  {
  if (m_driver)
    {
    ESP_LOGD(TAG, "Remove old '%s' modem driver", m_driver->GetModel());
    delete m_driver;
    m_driver = NULL;
    }

  ESP_LOGI(TAG, "Set modem driver to '%s'", ModelType);
  m_driver = MyCellularModemFactory.NewCellularModemDriver(ModelType);
  m_model = std::string(ModelType);
  m_mux_channels = m_driver->GetMuxChannels();
  m_mux_channel_CTRL = m_driver->GetMuxChannelCTRL();
  m_mux_channel_NMEA = m_driver->GetMuxChannelNMEA();
  m_mux_channel_DATA = m_driver->GetMuxChannelDATA();
  m_mux_channel_POLL = m_driver->GetMuxChannelPOLL();
  m_mux_channel_CMD = m_driver->GetMuxChannelCMD();

  if (m_model != "auto")
    MyEvents.SignalEvent("system.modem.installed", NULL);
  }

void modem::Ticker(std::string event, void* data)
  {
  // Pass ticker event to modem task:
  modem_or_uart_event_t ev;
  ev.event.type = TICKER1;
  QueueHandle_t queue = m_queue;
  if (queue) xQueueSend(queue,&ev,0);

  // GPS park pause:
  if (m_gps_stopticker > 0 && --m_gps_stopticker == 0)
    {
    ESP_LOGI(TAG, "Scheduled GPS stop");
    if (m_nmea) StopNMEA();
    }

  // GPS reactivation:
  if (m_gps_startticker > 0 && --m_gps_startticker == 0)
    {
    if (!m_nmea && m_gps_enabled && m_gps_usermode == GUM_DEFAULT)
      {
      if (m_ota_flashing)
        {
        m_nmea_ota_paused = true;
        }
      else
        {
        ESP_LOGI(TAG, "Scheduled GPS start");
        StartNMEA();
        }
      }
    else
      {
      ESP_LOGI(TAG, "GPS reactivation requested, but not enabled or in user mode");
      }
    }

    if (!m_nmea && !m_ota_flashing && m_gps_enabled && m_gps_usermode == GUM_DEFAULT &&
        m_gps_parkpause > 0 && StdMetrics.ms_v_env_on->AsBool() == false &&
        m_gps_reactivate > 0 &&
        m_gps_startticker == 0 && m_gps_stopticker == 0)
      {
      int gps_reactivate_delay = m_gps_reactivate * 60;
      if (m_gps_holiday > 0 && m_gps_holiday_multi > 0 &&
          StdMetrics.ms_v_env_parktime->AsInt() >= (m_gps_holiday * 86400))
        {
        gps_reactivate_delay *= m_gps_holiday_multi;
        }
      m_gps_startticker = gps_reactivate_delay;
      }
  }

void modem::EventListener(std::string event, void* data)
  {
  if (event == "system.shuttingdown")
    {
    if (m_state1 != PoweredOff)
      {
      MyBoot.ShutdownPending(TAG);
      SendSetState1(PoweringOff); // We are not in the task, so queue the state change
      }
    }
  else if (event == "ota.flash.starting")
    {
    m_ota_flashing = true;
    if (m_nmea != NULL)
      {
      ESP_LOGI(TAG, "OTA flash starting: pausing GPS NMEA stream");
      m_nmea_ota_paused = true;
      StopNMEA();
      }
    }
  else if (event == "ota.flash.done" || event == "ota.flash.abort")
    {
    m_ota_flashing = false;
    if (m_nmea_ota_paused)
      {
      m_nmea_ota_paused = false;
      if (!m_nmea && GPS_SHALL_START())
        {
        ESP_LOGI(TAG, "OTA flash ended: resuming GPS NMEA stream");
        StartNMEA();
        }
      }
    }
  else if (event == "vehicle.on")
    {
    if (!m_nmea && m_gps_enabled && m_gps_usermode == GUM_DEFAULT)
      {
      m_gps_startticker = 0;
      if (m_ota_flashing)
        {
        m_nmea_ota_paused = true;
        }
      else
        {
        ESP_LOGI(TAG, "Vehicle switched on, starting GPS");
        StartNMEA();
        }
      }
    m_gps_stopticker = 0;
    }
  else if (event == "vehicle.off")
    {
    if (m_nmea && m_gps_enabled && m_gps_usermode == GUM_DEFAULT && m_gps_parkpause > 0)
      {
      m_gps_stopticker = m_gps_parkpause;
      ESP_LOGI(TAG, "Vehicle switched off, scheduling GPS stop in %d seconds", m_gps_parkpause);
      }
    }
  else if (event == "system.modem.gpsstop")
    {
    if (!m_ota_flashing && m_gps_enabled && m_gps_usermode == GUM_DEFAULT && m_gps_parkpause > 0 && StdMetrics.ms_v_env_on->AsBool() == false)
      {
      int gps_reactivate_delay = m_gps_reactivate * 60;
      if (m_gps_holiday > 0 && m_gps_holiday_multi > 0 &&
          StdMetrics.ms_v_env_parktime->AsInt() >= (m_gps_holiday * 86400))
        {
        gps_reactivate_delay *= m_gps_holiday_multi;
        }
      m_gps_startticker = gps_reactivate_delay;
      m_gps_stopticker = StdMetrics.ms_v_env_parktime->AsInt() + gps_reactivate_delay;
      ESP_LOGI(TAG, "GPS stopped by GPS pause system, restarting in %d minutes", gps_reactivate_delay / 60);
      }
    }
  else if (event == "system.modem.gotgps")
    {
    if (m_nmea && m_gps_enabled && m_gps_usermode == GUM_DEFAULT && m_gps_parkpause > 0 && StdMetrics.ms_v_env_on->AsBool() == false)
      {
      m_gps_startticker = 0;
      m_gps_stopticker = m_gps_reactlock * 60;  // default 5 minutes
      ESP_LOGI(TAG, "GPS got fix, scheduling GPS stop in %d minutes", m_gps_reactivate);
      }
    }
  else if (event == "system.modem.gpsstart")
    {
    if (m_nmea && m_gps_enabled && m_gps_usermode == GUM_DEFAULT && m_gps_parkpause > 0 && StdMetrics.ms_v_env_on->AsBool() == false)
      {
      m_gps_startticker = 0;
      m_gps_stopticker = m_gps_reactlock * 60;  // default 5 minutes
      ESP_LOGI(TAG, "GPS is starting, scheduling GPS stop in %d minutes when GPS does not got a fix", m_gps_reactivate);
      }
    }
  else if (event == "vehicle.awake")
    {
    if (!m_nmea && m_gps_enabled && m_gps_usermode == GUM_DEFAULT && m_gps_parkpause > 0 && m_gps_awake_start && StdMetrics.ms_v_env_on->AsBool() == false)
      {
      m_gps_startticker = 0;
      if (m_ota_flashing)
        {
        m_nmea_ota_paused = true;
        }
      else
        {
        ESP_LOGI(TAG, "Vehicle awake, starting GPS");
        StartNMEA();
        m_gps_stopticker = m_gps_reactlock * 60;  // default 5 minutes
        }
      }
    }
  }

void modem::ConfigChanged(std::string event, void* data)
  {
  OvmsConfigParam* param = (OvmsConfigParam*)data;

  if (!param || param->GetName() == "modem")
    {
    m_gsmtime_enabled = MyConfig.GetParamValueBool("modem", "enable.gsmtime", false);
    bool enable_autotz = MyConfig.GetParamValueBool("modem", "enable.autotz", false);
    if (event == "config.mounted")
      {
      m_autotz_enabled = enable_autotz;
      }
    else if (enable_autotz != m_autotz_enabled)
      {
      m_autotz_enabled = enable_autotz;
      if (m_autotz_enabled)
        {
        if (!m_auto_tz.empty())
          MyTime.SetAutoTimezone(m_auto_tz);
        }
      else
        {
        MyTime.SetAutoTimezone("");
        }
      }
    if (m_nmea)
      {
      m_nmea->m_gpstime_enabled = MyConfig.GetParamValueBool("modem", "enable.gpstime", false);
      }

    bool enable_gps = MyConfig.GetParamValueBool("modem", "enable.gps", false);
    bool gps_reactawake = MyConfig.GetParamValueBool("modem", "gps.parkreactawake", false);
    int gps_parkpause = MyConfig.GetParamValueInt("modem", "gps.parkpause", 0);
    int gps_reactivate = MyConfig.GetParamValueInt("modem", "gps.parkreactivate", 0);
    int gps_reactlock = MyConfig.GetParamValueInt("modem", "gps.parkreactlock", 5);
    int gps_holiday = MyConfig.GetParamValueInt("modem", "gps.parkholiday", 3);
    int gps_holiday_multi = MyConfig.GetParamValueInt("modem", "gps.parkholiday.multi", 5);
    if (m_driver)
      {
      UpdateNetworkType();
      }
    if (event == "config.mounted")
      {
      // Init:
      m_gps_enabled = enable_gps;
      m_gps_parkpause = gps_parkpause;
      m_gps_reactivate = gps_reactivate;
      m_gps_reactlock = gps_reactlock;
      m_gps_holiday = gps_holiday;
      m_gps_holiday_multi = gps_holiday_multi;
      m_gps_awake_start = gps_reactawake;
      }
    else if (enable_gps != m_gps_enabled ||
            gps_parkpause != m_gps_parkpause || 
            gps_reactivate != m_gps_reactivate ||
            gps_reactlock != m_gps_reactlock ||
            gps_holiday != m_gps_holiday ||
            gps_holiday_multi != m_gps_holiday_multi ||
            gps_reactawake != m_gps_awake_start)
      {
      // User changed GPS configuration; translate to status change:
      m_gps_usermode = GUM_DEFAULT;
      m_gps_enabled = enable_gps;
      m_gps_awake_start = gps_reactawake;
      m_gps_parkpause = gps_parkpause;
      m_gps_reactivate = gps_reactivate;
      m_gps_reactlock = gps_reactlock;
      m_gps_holiday = gps_holiday;
      m_gps_holiday_multi = gps_holiday_multi;
      if (!m_nmea && GPS_SHALL_START())
        StartNMEA();
      else if (m_nmea && GPS_SHALL_STOP())
        StopNMEA();
      // Adjust stop ticker:
      if (m_nmea && m_gps_enabled && StdMetrics.ms_v_env_on->AsBool() == false && 
          StdMetrics.ms_v_env_parktime->AsInt() < m_gps_parkpause)
        m_gps_stopticker = m_gps_parkpause - StdMetrics.ms_v_env_parktime->AsInt();
      else
        m_gps_stopticker = m_gps_parkpause;

      int gps_reactivate_delay = m_gps_reactivate * 60;
      if (m_gps_holiday > 0 && m_gps_holiday_multi > 0 &&
          StdMetrics.ms_v_env_parktime->AsInt() >= (m_gps_holiday * 86400))
        {
        gps_reactivate_delay *= m_gps_holiday_multi;
        }
      m_gps_startticker = gps_reactivate_delay;
      }
    }

  if (event == "config.mounted" || !param || param->GetName() == "network")
    {
    // Network config has been changed, apply:
    m_good_dbm = MyConfig.GetParamValueFloat("network", "modem.sq.good", -93);
    m_bad_dbm = MyConfig.GetParamValueFloat("network", "modem.sq.bad", -95);
    }
  }

void modem::IncomingMuxData(GsmMuxChannel* channel)
  {
  // The MUX has indicated there is data on the specified channel

  // This maybe a big performance hit, so disable for the moment
  // ESP_LOGD(TAG, "IncomingMuxData(CHAN=%d, buffer used=%d)",channel->m_channel,channel->m_buffer.UsedSpace());

  if (channel->m_channel == m_mux_channel_CTRL)
    {
    channel->m_buffer.EmptyAll();
    }
  else if (channel->m_channel == m_mux_channel_NMEA)
    {
    StandardIncomingHandler(channel->m_channel, &channel->m_buffer);
    }
  else if (channel->m_channel == m_mux_channel_DATA)
    {
    if (m_state1 == NetMode)
      {
      uint8_t buf[256];
      size_t n;
      while ((m_ppp != NULL)&&(n = channel->m_buffer.Pop(sizeof(buf),buf)) > 0)
        {
        m_ppp->IncomingData(buf,n);
        }
      }
    else
      {
      StandardIncomingHandler(channel->m_channel, &channel->m_buffer);
      }
    }
  else if (channel->m_channel == m_mux_channel_POLL)
    {
    StandardIncomingHandler(channel->m_channel, &channel->m_buffer);
    }
  else if (channel->m_channel == m_mux_channel_CMD)
    {
    StandardIncomingHandler(channel->m_channel, &channel->m_buffer);
    }
  else
    {
    ESP_LOGW(TAG, "Unrecognised mux channel #%d", channel->m_channel);
    }
  }

void modem::SendSetState1(modem_state1_t newstate)
  {
  modem_or_uart_event_t ev;

  ev.event.type = SETSTATE;
  ev.event.data.newstate = newstate;

  QueueHandle_t queue = m_queue;
  if (queue) xQueueSend(queue,&ev,0);
  }

bool modem::IsStarted()
  {
  return (m_task != NULL);
  }

void modem::SetNetworkRegistration(network_regtype_t regtype, network_registration_t netreg)
  {
  if (netreg != m_netreg_d[regtype])
    {
    m_netreg_d[regtype] = netreg;

    // Need to re-calculate m_netreg as best of these
    network_registration_t highest = Unknown;
    for (size_t k=0; k<CELLULAR_NETREG_COUNT; k++)
      {
      if (highest < m_netreg_d[k]) highest = m_netreg_d[k];
      }
    if (highest != m_netreg)
      {
      m_netreg = highest;
      const char *v = ModemNetRegName(m_netreg);
      ESP_LOGI(TAG, "Network Registration status: %s", v);
      StdMetrics.ms_m_net_mdm_netreg->SetValue(v);
      UpdateNetworkType();

      if (m_netreg >= Registered && !m_sms_polled_reg)
        {
        m_sms_polled_reg = true;
        m_sms_poll_pending = true;
        m_sms_poll_retries = 0;
        }

      if (m_netreg == DeniedRegistration || m_netreg == NotRegistered)
        {
        m_netreg_retry_ticks = 10; // first retry after a short delay
        }
      else
        {
        m_netreg_retry_ticks = 0;
        }
      }
    }
  }

void modem::UpdateNetworkType()
  {
  std::string configured_type = MyConfig.GetParamValue("modem", "net.type", "auto");
  if (m_netreg == NotRegistered && configured_type != "auto")
    m_net_type_auto_override = true;
  else if (m_net_type_auto_override && m_netreg >= Registered)
    m_net_type_auto_override = false;

  if (m_driver)
    m_driver->SetNetworkType(m_net_type_auto_override ? "auto" : configured_type);
  }

void modem::SetProvider(std::string provider)
  {
  // Trim provider, if necessary
  provider.erase(provider.begin(),
                 std::find_if(provider.begin(), provider.end(),
                 std::not1(std::ptr_fun<int, int>(std::isspace))));

  if (m_provider.compare(provider) != 0)
    {
    m_provider = provider;
    ESP_LOGI(TAG, "Network Provider is: %s",m_provider.c_str());
    StdMetrics.ms_m_net_mdm_network->SetValue(m_provider);
    if (StdMetrics.ms_m_net_type->AsString() == "modem")
      {
      StdMetrics.ms_m_net_provider->SetValue(m_provider);
      }
    }
  }

void modem::SetSignalQuality(int newsq)
  {
  if (m_sq != newsq)
    {
    m_sq = newsq;
    ESP_LOGD(TAG, "Signal Quality is: %d (%d dBm)", m_sq, UnitConvert(sq, dbm, m_sq));
    StdMetrics.ms_m_net_mdm_sq->SetValue(m_sq, sq);
    UpdateNetMetrics();
    }
  }

void modem::ClearNetMetrics()
  {
  m_netreg = Unknown;
  for (size_t k=0; k<CELLULAR_NETREG_COUNT; k++) { m_netreg_d[k] = Unknown; }
  m_netreg_retry_ticks = 0;
  StdMetrics.ms_m_net_mdm_netreg->Clear();

  m_provider = "";
  StdMetrics.ms_m_net_mdm_network->Clear();

  m_sq = 99;
  m_good_signal = false;
  StdMetrics.ms_m_net_mdm_sq->Clear();

  if (StdMetrics.ms_m_net_type->AsString() == "modem")
    {
    StdMetrics.ms_m_net_provider->Clear();
    StdMetrics.ms_m_net_sq->Clear();
    }
  }

void modem::UpdateNetMetrics()
  {
  if (StdMetrics.ms_m_net_type->AsString() == "modem")
    {
    StdMetrics.ms_m_net_provider->SetValue(m_provider);
    StdMetrics.ms_m_net_sq->SetValue(m_sq, sq);
    float current_dbm = UnitConvert(sq, dbm, m_sq);
    if (m_good_signal && current_dbm < m_bad_dbm)
      m_good_signal = false;
    if (!m_good_signal && current_dbm > m_good_dbm)
      m_good_signal = true;
    StdMetrics.ms_m_net_good_sq->SetValue(m_good_signal);
    }
  }

////////////////////////////////////////////////////////////////////////////////
// Command interfaces

void cellular_tx(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  std::string msg;
  for (int k=0; k<argc; k++)
    {
    if (k>0)
      {
      msg.append(" ");
      }
    msg.append(argv[k]);
    }
  msg.append("\r\n");
  MyModem->tx(msg.c_str(),msg.length());
  }

void cellular_muxtx(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  int channel = atoi(argv[0]);

  std::string msg;
  for (int k=1; k<argc; k++)
    {
    if (k>1)
      {
      msg.append(" ");
      }
    msg.append(argv[k]);
    }
  msg.append("\r\n");
  MyModem->muxtx(channel,msg.c_str(),msg.length());
  }

void cellular_cmd(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  std::string msg;

  PowerMode pm = MyModem ? MyModem->GetPowerMode() : Off;
  if (pm != On && pm != Devel)
    {
    if (verbosity >= COMMAND_RESULT_MINIMAL)
      {
      writer->puts("ERROR: MODEM not powered on!");
      }
    return;
    }
  else
    {
    OvmsMutexLock lock(&MyModem->m_cmd_mutex, 3000);
    if (!lock.IsLocked())
      {
      if (verbosity >= COMMAND_RESULT_MINIMAL)
        {
        writer->puts("ERROR: MODEM command channel in use, please retry");
        }
      return;
      }

    MyModem->m_cmd_output.clear();
    MyModem->m_cmd_running = true;

    for (int k=0; k<argc; k++)
      {
      if (k>0)
        {
        msg.append(" ");
        }
      msg.append(argv[k]);
      }
    msg.append("\r\n");
    if (!MyModem->txcmd(msg.c_str(),msg.length()))
      {
      if (verbosity >= COMMAND_RESULT_MINIMAL)
        {
        writer->puts("ERROR: MODEM command channel not available!");
        }
      return;
      }

    // Wait for command to finish:
    bool done = MyModem->m_cmd_done.Take(pdMS_TO_TICKS(5000));

    MyModem->m_cmd_running = false;
    if (verbosity >= COMMAND_RESULT_MINIMAL)
      {
      writer->write(MyModem->m_cmd_output.c_str(), MyModem->m_cmd_output.size());
      if (!done) writer->puts("[TIMEOUT]");
      }
    MyModem->m_cmd_output.clear();
    }
  }

void cellular_sendsms(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  std::string text;
  for (int k = 1; k < argc; k++)
    {
    if (k > 1)
      text.push_back('\n');
    text.append(argv[k]);
    }

  std::string resp;
  bool done = MySms.SendSms(argv[0], text, &resp);
  writer->write(resp.c_str(), resp.size());
  if (!done && resp.compare(0, 6, "ERROR:") != 0)
    writer->puts("[TIMEOUT]");
  else if (done && !resp.empty() && resp.back() != '\n')
    writer->puts("");
  }

void cellular_sendussd(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  PowerMode pm = MyModem ? MyModem->GetPowerMode() : Off;
  if (pm != On && pm != Devel)
    {
    writer->puts("ERROR: MODEM not powered on!");
    return;
    }
  else
    {
    OvmsMutexLock lock(&MyModem->m_cmd_mutex, 3000);
    if (!lock.IsLocked())
      {
      writer->puts("ERROR: MODEM command channel in use, please retry");
      return;
      }

    MyModem->m_cmd_output.clear();
    MyModem->m_cmd_running = true;

    // Request USSD transmission:
    std::string msg = "AT+CUSD=1,\"";
    msg.append(argv[0]);
    msg.append("\",15\r\n");

    if (!MyModem->txcmd(msg.c_str(), msg.length()))
      {
      writer->puts("ERROR: MODEM command channel not available!");
      MyModem->m_cmd_running = false;
      MyModem->m_cmd_output.clear();
      return;
      }

    // Wait for command to finish:
    bool done = MyModem->m_cmd_done.Take(pdMS_TO_TICKS(7000));

    MyModem->m_cmd_running = false;

    msg = MyModem->m_cmd_output;
    writer->write(msg.c_str(), msg.size());

    if (!done) writer->puts("[TIMEOUT]");

    MyModem->m_cmd_output.clear();
    }
  }

void cellular_status(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  MyModem->SupportSummary(writer, (strcmp(cmd->GetName(), "debug") == 0));
  }

void modem_setstate(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  const char* statename = cmd->GetName();

  if (!MyModem->IsStarted())
    {
    writer->puts("Error: MODEM task is not running");
    return;
    }

  for (int newstate = (int)modem::None;
        (newstate <= (int)modem::Development);
        newstate++)
    {
    if (strcmp(statename,ModemState1Name((modem::modem_state1_t)newstate)) == 0)
      {
      writer->printf("Set modem to state: %s\n",statename);
      MyModem->SendSetState1((modem::modem_state1_t)newstate);
      return;
      }
    }

  writer->printf("Error: Unrecognised state %s\n",statename);
  }

void modem_gps_status(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  writer->printf("GPS status: autostart %s, currently %s.\n",
    MyConfig.GetParamValueBool("modem", "enable.gps", false) ? "enabled" : "disabled",
    (MyModem && MyModem->m_nmea) ? "running" : "not running");
  }

void modem_gps_start(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  if (!MyModem || !MyModem->m_mux || !MyModem->m_mux->IsMuxUp())
    {
    writer->puts("ERROR: Modem not ready");
    return;
    }
  if (MyModem->m_nmea)
    {
    writer->puts("GPS already running.");
    return;
    }

  MyModem->m_gps_usermode = modem::GUM_START;
  if (MyModem->StartNMEA())
    {
    writer->puts("GPS started (may take a minute to find satellites).");
    }
  else
    {
    writer->puts("ERROR: GPS startup failed.");
    }
  }

void modem_gps_stop(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  if (!MyModem || !MyModem->m_mux || !MyModem->m_mux->IsMuxUp())
    {
    writer->puts("ERROR: Modem not ready");
    return;
    }
  if (!MyModem->m_nmea)
    {
    writer->puts("GPS already stopped.");
    return;
    }

  MyModem->m_gps_usermode = modem::GUM_STOP;
  MyModem->StopNMEA();
  writer->puts("GPS stopped.");
  }

void cellular_drivers(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  writer->puts("Type       Name");
  for (OvmsCellularModemFactory::map_modemdriver_t::iterator k=MyCellularModemFactory.m_drivermap.begin();
       k!=MyCellularModemFactory.m_drivermap.end();
       ++k)
    {
    writer->printf("%-10.10s %s\n",k->first,k->second.name);
    }
  }

void modem::SetAutoTimezone(int quarters)
  {
  if (quarters < -48 || quarters > 56)
    {
    ESP_LOGW(TAG, "Invalid timezone offset quarters: %d", quarters);
    return;
    }

  int total_mins = quarters * 15;
  char buf[32];
  if (total_mins == 0)
    {
    snprintf(buf, sizeof(buf), "UTC");
    }
  else
    {
    // POSIX TZ specifies offset to ADD to local time to get UTC.
    // Hence, east of GMT (total_mins > 0) has a negative sign in POSIX!
    // Note: Do NOT use '<>' angle brackets because newlib in ESP-IDF 3.3.x does not support them!
    char posix_sign = (total_mins > 0) ? '-' : '+';
    int abs_mins = abs(total_mins);
    int hours = abs_mins / 60;
    int mins = abs_mins % 60;
    if (mins != 0)
      snprintf(buf, sizeof(buf), "UTC%c%d:%02d", posix_sign, hours, mins);
    else
      snprintf(buf, sizeof(buf), "UTC%c%d", posix_sign, hours);
    }

  m_auto_tz = buf;
  if (m_autotz_enabled)
    {
    MyTime.SetAutoTimezone(m_auto_tz);
    }
  }

////////////////////////////////////////////////////////////////////////////////
// Development assistance functions

void modem::DevelopmentHexDump(const char* prefix, const char* data, size_t length, size_t colsize /*=16*/)
  {
  char* buffer = NULL;
  int rlength = (int)length;

  while (rlength>0)
    {
    rlength = FormatHexDump(&buffer, data, rlength, colsize);
    data += colsize;
    ESP_LOGI(TAG, "%s: %s", prefix, buffer);
    }

  if (buffer) free(buffer);
  }

////////////////////////////////////////////////////////////////////////////////
// Modem Initialisation and Registrations

class CellularModemInit
  {
  public: CellularModemInit();
} MyModemInit  __attribute__ ((init_priority (4600)));

CellularModemInit::CellularModemInit()
  {
  ESP_LOGI(TAG, "Initialising CELLULAR (4600)");

  OvmsCommand* cmd_cellular = MyCommandApp.RegisterCommand("cellular","CELLULAR MODEM framework",cellular_status, "", 0, 0, false);
  cmd_cellular->RegisterCommand("tx","Transmit data on CELLULAR MODEM",cellular_tx, "", 1, INT_MAX);
  cmd_cellular->RegisterCommand("muxtx","Transmit data on CELLULAR MODEM MUX",cellular_muxtx, "<chan> <data>", 2, INT_MAX);
  cmd_cellular->RegisterCommand("cmd","Send CELLULAR MODEM AT command",cellular_cmd, "<command>", 1, INT_MAX);
  cmd_cellular->RegisterCommand("sendsms","Send SMS message",cellular_sendsms, "<receiver> <text> [<text>…]\n"
    "<receiver> needs to be given in international format with leading '+'\n"
    "Multiple <text> will be sent as multiple lines.", 2, INT_MAX);
  cmd_cellular->RegisterCommand("sendussd","Send USSD code",cellular_sendussd, "<code>\n"
    "USSD support depends on the provider. Common <code> examples:\n"
    " *100# or *101# = query account balance\n"
    " *135# = query phone number\n"
    "If a response is received, it will be forwarded as a text notification (subtype \"modem.received.ussd\").", 1, 1);
  cmd_cellular->RegisterCommand("drivers","Show supported CELLULAR MODEM drivers",cellular_drivers, "", 0, 0);
  OvmsCommand* cmd_status = cmd_cellular->RegisterCommand("status","Show CELLULAR MODEM status",cellular_status, "[debug]", 0, 0, false);
  cmd_status->RegisterCommand("debug","Show extended CELLULAR MODEM status",cellular_status, "", 0, 0, false);

  OvmsCommand* cmd_setstate = cmd_cellular->RegisterCommand("setstate","CELLULAR MODEM state change framework");
  for (int x = modem::CheckPowerOff; x<=modem::PowerOffOn; x++)
    {
    cmd_setstate->RegisterCommand(ModemState1Name((modem::modem_state1_t)x),"Force CELLULAR MODEM state change",modem_setstate);
    }

  OvmsCommand* cmd_gps = cmd_cellular->RegisterCommand("gps", "GPS/GNSS state control", modem_gps_status);
  cmd_gps->RegisterCommand("status", "GPS/GNSS status", modem_gps_status);
  cmd_gps->RegisterCommand("start", "Start GPS/GNSS", modem_gps_start);
  cmd_gps->RegisterCommand("stop", "Stop GPS/GNSS", modem_gps_stop);

  MySms.Init(cmd_cellular);

  MyConfig.RegisterParam("modem", "Modem Configuration", true, true);
  // Our instances:
  //   'driver': Driver to use (default: auto)
  //   'gsmlock': GSM network to lock to (at COPS stage)
  //   'apn': GSM APN
  //   'apn.user': GSM username
  //   'apn.password': GMS password
  //   'enable.sms': Is SMS enabled? yes/no (default: yes)
  //   'enable.sms.cmd': Allow shell commands via SMS? yes/no (default: no)
  //   'sms.cmd.reply': Send SMS reply with command output? yes/no (default: yes)
  //   'sms.whitelist': Comma-separated list of authorized sender phone numbers
  //   'enable.net': Is NET enabled? yes/no (default: yes)
  //   'enable.gps': Is GPS enabled? yes/no (default: no)
  //   'enable.gpstime': use GPS time as system time? yes/no (default: no)
  //   'enable.gsmtime': use GSM time as system time? yes/no (default: no)
  //   'enable.autotz': automatically set timezone from cellular network (NITZ)? yes/no (default: no)
  }
