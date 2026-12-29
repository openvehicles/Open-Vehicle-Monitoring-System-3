/*
;    Project:       Open Vehicle Monitor System
;
;    Vittil crash reports: the glue between OVMS and the Vittil SDK
;    (components/vittil). The SDK is started once the system is up and the
;    module has a project key:
;
;      config set vittil key <the project's key, from Settings in the Vittil app>
;
;    Without a key nothing is started and nothing leaves the module. The
;    firmware version sent is the build's own (git describe), which the SDK
;    reads from the app descriptor.
;
;    The SDK sends through OVMS's own HTTP path: Mongoose on the network
;    manager's task. The three functions below (Begin, Write, End) are the
;    SDK's transport (vittil_transport_t in vittil.h); ESP-IDF's HTTP client
;    is not linked. The server is verified against the one root its
;    certificate chains to, GTS Root R4, which this component carries
;    (trustedca/gts_root_r4.pem); the module's trusted CA list is not used
;    and not changed.
;
;    The ping follows the link OVMS sends over: the SDK's own interval
;    (CONFIG_VITTIL_PING_INTERVAL_S, 30 minutes) on Wi-Fi, and
;    CONFIG_OVMS_VITTIL_MODEM_PING_S (six hours) on the modem, whose data
;    is metered on most modules.
;
;    MIT licence, as the rest of OVMS.
*/

#include "ovms_log.h"
static const char *TAG = "ovms-vittil";

#include <string.h>
#include <sdkconfig.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "ovms_config.h"
#include "ovms_events.h"
#include "ovms_netmanager.h"
#include "metrics_standard.h"
#include "ovms_vittil.h"
#include "vittil.h"

OvmsVittil MyVittil __attribute__ ((init_priority (8900)));

// A request is given up when nothing moves for this long: no connection,
// no byte taken, no answer.
#define VITTIL_QUIET_S 30

// The SDK sends one request at a time from its own task, so there is one
// request. Its fields are read and written under the Mongoose lock only:
// the callback runs on the network manager's task inside its poll, which
// holds that lock.
static struct
  {
  SemaphoreHandle_t wake;       // given by the callback when something changed
  struct mg_connection* nc;     // NULL once Mongoose has closed it
  bool connected;               // connected, and over https verified
  int status;                   // the answer's HTTP status, 0 until it came
  } s_req;

static void MongooseCallback(struct mg_connection* nc, int ev, void* p)
  {
  if (nc != s_req.nc)
    return; // a connection End() has let go of
  switch (ev)
    {
    case MG_EV_CONNECT:
      if (*(int*)p != 0)
        {
        ESP_LOGW(TAG, "Connection failed (%d)", *(int*)p);
        nc->flags |= MG_F_CLOSE_IMMEDIATELY; // MG_EV_CLOSE follows
        return;
        }
      s_req.connected = true;
      break;
    case MG_EV_SEND:
      break;
    case MG_EV_HTTP_REPLY:
      s_req.status = ((struct http_message*)p)->resp_code;
      nc->flags |= MG_F_CLOSE_IMMEDIATELY;
      break;
    case MG_EV_TIMER:
      ESP_LOGW(TAG, "Nothing moved for %d s: connection closed", VITTIL_QUIET_S);
      nc->flags |= MG_F_CLOSE_IMMEDIATELY; // MG_EV_CLOSE follows
      return;
    case MG_EV_CLOSE:
      s_req.nc = NULL;
      break;
    default:
      return;
    }
  xSemaphoreGive(s_req.wake);
  }

enum { CONNECTED, SENT, ANSWERED };

// Blocks the SDK's task until the request is that far. False when the
// connection closed first. The connection's timer ends every wait; the
// timeout here is for a network manager that stopped polling.
static bool WaitUntil(int what)
  {
  for (;;)
    {
      {
      auto mglock = MyVittil.MongooseLock();
      if (what == ANSWERED && s_req.status)
        return true; // the connection is closed once its answer is read
      if (!s_req.nc)
        return false;
      if (what == CONNECTED && s_req.connected)
        return true;
      if (what == SENT && s_req.nc->send_mbuf.len == 0)
        return true;
      }
    if (xSemaphoreTake(s_req.wake, pdMS_TO_TICKS((VITTIL_QUIET_S + 10) * 1000)) != pdTRUE)
      return false;
    }
  }

// Lets go of the connection, if Mongoose has not closed it already: it
// is closed at the next poll and its events are no longer ours.
static void LetGo()
  {
  auto mglock = MyVittil.MongooseLock();
  if (s_req.nc)
    {
    s_req.nc->flags |= MG_F_CLOSE_IMMEDIATELY;
    s_req.nc = NULL;
    }
  }

// Opens the POST and queues its head. An https URL is verified against
// the component's own root.
static esp_err_t Begin(const char* url, const char* auth, size_t len, void** handle)
  {
  if (!url || !handle)
    return ESP_ERR_INVALID_ARG;
  int n = 0;
    {
    auto mglock = MyVittil.MongooseLock(pdMS_TO_TICKS(3000));
    if (!mglock)
      return ESP_ERR_TIMEOUT;
    struct mg_mgr* mgr = MyNetManager.GetMongooseMgr();
    if (!mgr)
      return ESP_ERR_INVALID_STATE;

    struct mg_str scheme, user, host, path, query, fragment;
    unsigned int port = 0;
    if (mg_parse_uri(mg_mk_str(url), &scheme, &user, &host, &port, &path, &query, &fragment) != 0
        || host.len == 0 || path.len == 0)
      return ESP_ERR_INVALID_ARG;
    bool tls = (mg_vcmp(&scheme, "https") == 0);
    char address[80];
    n = snprintf(address, sizeof(address), "tcp://%.*s:%u", (int)host.len, host.p, port ? port : (tls ? 443 : 80));
    if (n < 0 || n >= (int)sizeof(address))
      return ESP_ERR_INVALID_ARG;

    struct mg_connect_opts opts = {};
    if (tls)
      {
      extern const char root[] asm("_binary_gts_root_r4_pem_start");
      opts.ssl_ca_cert = root;
      }

    xSemaphoreTake(s_req.wake, 0); // a wake left by the request before
    s_req.connected = false;
    s_req.status = 0;
    s_req.nc = mg_connect_opt(mgr, address, MongooseCallback, opts);
    if (!s_req.nc)
      return ESP_FAIL;
    mg_set_protocol_http_websocket(s_req.nc);
    mg_set_timer(s_req.nc, mg_time() + VITTIL_QUIET_S);
    // the path with all after it; the host with its port, as the URL has them
    n = mg_printf(s_req.nc, "POST %s HTTP/1.1\r\nHost: %.*s\r\nContent-Type: application/json\r\n"
                        "%s%s%sContent-Length: %u\r\nConnection: close\r\n\r\n",
              path.p, (int)(path.p - host.p), host.p,
              auth ? "Authorization: " : "", auth ? auth : "", auth ? "\r\n" : "", (unsigned)len);
    }
  if (n <= 0 || !WaitUntil(CONNECTED))
    {
    LetGo();
    return n <= 0 ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
  *handle = &s_req;
  return ESP_OK;
  }

// Queues one piece of the body and waits until the network has taken it,
// so a coredump is in memory one piece at a time.
static esp_err_t Write(void* handle, const void* data, size_t len)
  {
  if (!data || len == 0)
    return len == 0 ? ESP_OK : ESP_ERR_INVALID_ARG;
    {
    auto mglock = MyVittil.MongooseLock();
    if (!s_req.nc)
      return ESP_FAIL;
    mg_set_timer(s_req.nc, mg_time() + VITTIL_QUIET_S);
    if (mg_send(s_req.nc, data, len) != len)
      return ESP_FAIL; // no memory for the piece: End() lets go
    }
  return WaitUntil(SENT) ? ESP_OK : ESP_FAIL;
  }

// With the whole body sent, waits for the answer and returns its status.
// Lets go of the connection on every path.
static int End(void* handle, bool whole)
  {
  if (whole)
    {
      {
      auto mglock = MyVittil.MongooseLock();
      if (s_req.nc)
        mg_set_timer(s_req.nc, mg_time() + VITTIL_QUIET_S);
      }
    WaitUntil(ANSWERED);
    }
  LetGo();
  return (whole && s_req.status) ? s_req.status : -1;
  }

// The ping interval for the link OVMS sends over now (m.net.type, set by
// the network manager before its event). With no link the interval stays:
// nothing is sent until there is one. The SDK counts a changed interval
// from the last ping, so the modem never sends one for the change, and
// Wi-Fi sends one at once only if its 30 minutes are over.
void OvmsVittil::PingByLink()
  {
#ifdef CONFIG_VITTIL_PING
  std::string link = StdMetrics.ms_m_net_type->AsString();
  if (link == "modem")
    vittil_set_ping_interval(CONFIG_OVMS_VITTIL_MODEM_PING_S);
  else if (link == "wifi")
    vittil_set_ping_interval(CONFIG_VITTIL_PING_INTERVAL_S);
#endif
  }

void OvmsVittil::InterfaceChange(std::string event, void* data)
  {
  PingByLink();
  }

// Called on the events task only, so m_started needs no lock.
void OvmsVittil::Start()
  {
  if (m_started || !s_req.wake)
    return; // no wake: the constructor said so

  std::string key = MyConfig.GetParamValue("vittil", "key");
  if (!key.empty())
    {
    if (vittil_set_key(key.c_str()) != ESP_OK)
      return; // the SDK said why; the key itself is never logged
    }
  else if (sizeof(CONFIG_VITTIL_PROJECT_KEY) == 1)
    {
    ESP_LOGI(TAG, "No project key (config set vittil key <key>): not started");
    return;
    }

  // Not supported is the answer of a firmware configured to send through
  // ESP-IDF's HTTP client instead (VITTIL_TRANSPORT in menuconfig).
  PingByLink(); // the link may be up already: the start line then says its interval
  static const vittil_transport_t transport = { Begin, Write, End };
  esp_err_t err = vittil_set_transport(&transport);
  if (err == ESP_OK || err == ESP_ERR_NOT_SUPPORTED)
    err = vittil_start();
  if (err != ESP_OK)
    {
    ESP_LOGE(TAG, "Vittil not started: %s", esp_err_to_name(err));
    return;
    }
  m_started = true;
  }

void OvmsVittil::SystemStart(std::string event, void* data)
  {
  Start();
  }

// A key set on a running module starts the SDK without a reboot. Once
// started, the SDK keeps its key until the next boot.
void OvmsVittil::ConfigChanged(std::string event, void* data)
  {
  OvmsConfigParam* param = (OvmsConfigParam*) data;
  if (param && param->GetName() == "vittil")
    Start();
  }

OvmsVittil::OvmsVittil()
  {
  ESP_LOGI(TAG, "Initialising Vittil crash reports (8900)");

  m_started = false;
  s_req.wake = xSemaphoreCreateBinary();
  if (!s_req.wake)
    ESP_LOGE(TAG, "No memory for the transport: Vittil will not start");
  MyConfig.RegisterParam("vittil", "Vittil crash reports", true, false);

  using std::placeholders::_1;
  using std::placeholders::_2;
  MyEvents.RegisterEvent(TAG,"system.start", std::bind(&OvmsVittil::SystemStart, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"config.changed", std::bind(&OvmsVittil::ConfigChanged, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"network.interface.change", std::bind(&OvmsVittil::InterfaceChange, this, _1, _2));
  }
