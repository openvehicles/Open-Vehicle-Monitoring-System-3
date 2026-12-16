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
static const char *TAG = "ovms-server-v3";

#include <string.h>
#include <stdint.h>
#include <vector>
#include <algorithm>
#include <lwip/sockets.h>
#include <lwip/inet.h>
#include <netdb.h>
#include "ovms_server_v3.h"
#include "ovms_utils.h"
#include "buffered_shell.h"
#include "ovms_command.h"
#include "ovms_metrics.h"
#include "metrics_standard.h"
#include "esp_system.h"              // <- for esp_random() (jitter)
#include "id_filter.h"               // <- use IdFilter for pattern matching
#if CONFIG_MG_ENABLE_SSL
  #include "ovms_tls.h"
#endif

OvmsServerV3 *MyOvmsServerV3 = NULL;
size_t MyOvmsServerV3Modifier = 0;
size_t MyOvmsServerV3Reader = 0;

bool OvmsServerV3ReaderCallback(OvmsNotifyType* type, OvmsNotifyEntry* entry)
  {
  if (MyOvmsServerV3)
    return MyOvmsServerV3->IncomingNotification(type, entry);
  else
    return true; // No server v3 running, so just discard
  }

bool OvmsServerV3ReaderFilterCallback(OvmsNotifyType* type, const char* subtype)
  {
  if (MyOvmsServerV3)
    return MyOvmsServerV3->NotificationFilter(type, subtype);
  else
    return false;
  }

static void OvmsServerV3MongooseCallback(struct mg_connection *nc, int ev, void *p)
  {
  struct mg_mqtt_message *msg = (struct mg_mqtt_message *) p;
  switch (ev)
    {
    case MG_EV_POLL:
      {
      if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
        {
        // Transmit metrics classified as 'immediately' if indicated by MetricModified():
        if (!MyOvmsServerV3->m_ota_paused)
          {
          bool have_immediately = MyOvmsServerV3->m_have_immediately.exchange(false);
          if (have_immediately)
            {
            MyOvmsServerV3->TransmitImmediateMetrics();
            }
          }
        // Transmit queued events:
        if (uxQueueMessagesWaiting(MyOvmsServerV3->m_eventqueue))
          {
          MyOvmsServerV3->TransmitEvents();
          }
#ifdef CONFIG_OVMS_SC_JAVASCRIPT_DUKTAPE
        // Check for completed async Javascript jobs:
        MyOvmsServerV3->CheckDuktapeJobsCompleted();
#endif
        }
      }
      break;
    case MG_EV_CONNECT:
      {
      int *success = (int*)p;
      ESP_LOGD(TAG, "OvmsServerV3MongooseCallback(MG_EV_CONNECT=%d)",*success);
      if (!MyOvmsServerV3 || MyOvmsServerV3->m_mgconn != nc)
        {
        ESP_LOGI(TAG, "Canceling connection");
        nc->flags |= MG_F_CLOSE_IMMEDIATELY;
        break;
        }
      if (*success == 0)
        {
        // Successful connection
        ESP_LOGI(TAG, "Connection successful");
        struct mg_send_mqtt_handshake_opts opts;
        memset(&opts, 0, sizeof(opts));
        //If no user/password is set avoid sending an empty string
        opts.user_name = MyOvmsServerV3->m_user.empty() ? NULL : MyOvmsServerV3->m_user.c_str();
        opts.password = MyOvmsServerV3->m_password.empty() ? NULL : MyOvmsServerV3->m_password.c_str();
        opts.will_topic = MyOvmsServerV3->m_will_topic.c_str();
        opts.will_message = "no";
        opts.flags |= MG_MQTT_WILL_RETAIN;
        opts.keep_alive = MyOvmsServerV3->m_updatetime_keepalive;
        mg_set_protocol_mqtt(nc);
        mg_send_mqtt_handshake_opt(nc, MyOvmsServerV3->m_clientid.c_str(), opts);
        MyOvmsServerV3->m_connretry = MyOvmsServerV3->m_updatetime_probe; // Timeout for the MQTT handshake
        }
      else
        {
        // Connection failed
        ESP_LOGW(TAG, "Connection failed");
        MyOvmsServerV3->m_mgconn = NULL;
        StandardMetrics.ms_s_v3_connected->SetValue(false);
        StandardMetrics.ms_s_v3_peers->SetValue(0);
        MyOvmsServerV3->SetStatus("Error: Connection failed", true, OvmsServerV3::WaitReconnect);
        MyOvmsServerV3->m_connretry = 30;
        MyOvmsServerV3->m_connection_counter = 0;
        }
      }
      break;
    case MG_EV_MQTT_CONNACK:
      ESP_LOGD(TAG, "OvmsServerV3MongooseCallback(MG_EV_MQTT_CONNACK)");
      if (!MyOvmsServerV3 || MyOvmsServerV3->m_mgconn != nc)
        break;
      if (msg->connack_ret_code != MG_EV_MQTT_CONNACK_ACCEPTED)
        {
        ESP_LOGE(TAG, "Got MQTT connection error: %d\n", msg->connack_ret_code);
        MyOvmsServerV3->Disconnect();
        MyOvmsServerV3->m_connection_counter = 0;
        if (msg->connack_ret_code == MG_EV_MQTT_CONNACK_SERVER_UNAVAILABLE)
          {
          // Server side issue:
          MyOvmsServerV3->SetStatus("Server temporarily unavailable", true, OvmsServerV3::WaitReconnect);
          MyOvmsServerV3->m_connretry = 30;
          }
        else
          {
          // Auth issue, user needs to fix config, suspend reconnect to avoid IP blocking:
          MyOvmsServerV3->SetStatus("Authentication error (wrong user/password/client ID)", true, OvmsServerV3::Disconnected);
          MyOvmsServerV3->m_connretry = -1;
          MyNotify.NotifyStringf("alert", "server.v3.auth.failure",
            "Incorrect server V3 login credentials or client ID (MQTT CONNACK return code 0x%02X)\n"
            "V3 server connection suspended, verify configuration",
            msg->connack_ret_code);
          }
        }
      else
        {
        MyOvmsServerV3->m_sendall = true;
        MyOvmsServerV3->m_notify_info_pending = true;
        MyOvmsServerV3->m_notify_error_pending = true;
        MyOvmsServerV3->m_notify_alert_pending = true;
        MyOvmsServerV3->m_notify_data_pending = true;
        MyOvmsServerV3->m_notify_data_waitcomp = 0;
        MyOvmsServerV3->m_notify_data_waittype = NULL;
        MyOvmsServerV3->m_notify_data_waitentry = NULL;
        StandardMetrics.ms_s_v3_connected->SetValue(true);
        MyOvmsServerV3->SetStatus("OVMS V3 MQTT login successful", false, OvmsServerV3::Connected);
        MyOvmsServerV3->m_connretry = 0;
        MyOvmsServerV3->m_connect_jitter = -1; // reset: allow new jitter selection in next network phase
        }
      break;
    case MG_EV_MQTT_SUBACK:
      ESP_LOGV(TAG, "OvmsServerV3MongooseCallback(MG_EV_MQTT_SUBACK)");
      ESP_LOGI(TAG, "Subscription acknowledged");
      if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
        {
        MyOvmsServerV3->NoteReceive();
        }
      break;
    case MG_EV_MQTT_PUBLISH:
      ESP_LOGV(TAG, "OvmsServerV3MongooseCallback(MG_EV_MQTT_PUBLISH)");
      ESP_LOGI(TAG, "Incoming message %.*s: %.*s", (int) msg->topic.len,
             msg->topic.p, (int) msg->payload.len, msg->payload.p);
      if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
        {
        MyOvmsServerV3->IncomingMsg(std::string(msg->topic.p,msg->topic.len),
                                    std::string(msg->payload.p,msg->payload.len));
        if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
          MyOvmsServerV3->NoteReceive();
        if (msg->qos == 1)
          {
          mg_mqtt_puback(nc, msg->message_id);
          }
        else if (msg->qos == 2)
          {
          mg_mqtt_pubrec(nc, msg->message_id);
          }
        }
      break;
    case MG_EV_MQTT_PUBACK:
      ESP_LOGV(TAG, "OvmsServerV3MongooseCallback(MG_EV_MQTT_PUBACK)");
      ESP_LOGI(TAG, "Message publishing acknowledged (msg_id: %d)", msg->message_id);
      if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
        {
        MyOvmsServerV3->NoteReceive();
        }
      break;
    case MG_EV_MQTT_PUBREL:
      ESP_LOGV(TAG, "OvmsServerV3MongooseCallback(MG_EV_MQTT_PUBREL)");
      if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
        {
        MyOvmsServerV3->NoteReceive();
        mg_mqtt_pubcomp(nc, msg->message_id);
        }
      break;
    case MG_EV_MQTT_PUBREC:
      ESP_LOGV(TAG, "OvmsServerV3MongooseCallback(MG_EV_MQTT_PUBREC)");
      if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
        {
        MyOvmsServerV3->NoteReceive();
        MyOvmsServerV3->IncomingPubRec(msg->message_id);
        }
      break;
    case MG_EV_MQTT_PUBCOMP:
      ESP_LOGV(TAG, "OvmsServerV3MongooseCallback(MG_EV_MQTT_PUBCOMP)");
      if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
        {
        MyOvmsServerV3->NoteReceive();
        }
      break;
    case MG_EV_MQTT_PINGRESP:
    case MG_EV_MQTT_UNSUBACK:
      if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
        {
        MyOvmsServerV3->NoteReceive();
        }
      break;
    case MG_EV_CLOSE:
      ESP_LOGD(TAG, "OvmsServerV3MongooseCallback(MG_EV_CLOSE)");
      if (MyOvmsServerV3 && MyOvmsServerV3->m_mgconn == nc)
        {
        // unexpected close event, schedule reconnect:
        MyOvmsServerV3->Disconnect();
        MyOvmsServerV3->SetStatus("Connection lost, reconnecting", true, OvmsServerV3::WaitReconnect);
        MyOvmsServerV3->m_connretry = 60;
        MyOvmsServerV3->m_connection_counter = 0;
        }
      break;
    default:
      break;
    }
  }

OvmsServerV3::OvmsServerV3(const char* name)
  : OvmsServer(name), m_metrics_filter(TAG), m_metrics_priority(TAG), m_metrics_immediately(TAG)
  {
  if (MyOvmsServerV3Modifier == 0)
    {
    MyOvmsServerV3Modifier = MyMetrics.RegisterModifier();
    ESP_LOGI(TAG, "OVMS Server V3 registered metric modifier is #%d",MyOvmsServerV3Modifier);
    }

  m_state = Undefined;
  m_last_rx = 0;
  m_connected_since = 0;
  m_probe_sent = false;
  SetStatus("Server has been started", false, WaitNetwork);
  m_connretry = 0;
  m_connection_counter = 0;
  m_mgconn = NULL;
  m_sendall = false;
  m_lasttx = 0;
  m_lasttx_sendall = 0;
  m_lasttx_priority = 0;
  m_peers = 0;
  m_updatetime_idle = 600;
  m_updatetime_connected = 10;
  m_updatetime_on = 5;  
  m_updatetime_awake = 60;
  m_updatetime_charging = 10;
  m_updatetime_sendall = 1200;
  m_updatetime_keepalive = 29*60;
  m_updatetime_probe = 60;
  m_liveness_enabled = false;
  m_legacy_event_topic = true;
  m_retain_depth_limit = false;
  m_notify_info_pending = false;
  m_notify_error_pending = false;
  m_notify_alert_pending = false;
  m_notify_data_pending = false;
  m_notify_data_waitcomp = 0;
  m_notify_data_waittype = NULL;
  m_notify_data_waitentry = NULL;
  m_connection_available = false;
  m_conn_stable_wait = 10;          // seconds network must be stable before first connect
  m_conn_jitter_max  = 5;           // max random extra seconds
  m_connect_jitter   = -1;          // -1 = not yet chosen
  m_updatetime_priority = false;
  m_updatetime_immediately = false;
  m_ota_paused = false;
  m_have_immediately = false;
  m_max_per_call_sendall = 100;      // max messages to send per Ticker1 call in sendall mode, default 100
  m_max_per_call_modified = 150;     // max messages to send per Ticker1 call in modified mode, default 150
  m_eventqueue = xQueueCreate(CONFIG_OVMS_HW_EVENT_QUEUE_SIZE, sizeof(const char*));

  ESP_LOGI(TAG, "OVMS Server v3 running");

  #undef bind  // Kludgy, but works
  using std::placeholders::_1;
  using std::placeholders::_2;
  MyMetrics.RegisterListener(TAG, "*", std::bind(&OvmsServerV3::MetricModified, this, _1));

  if (MyOvmsServerV3Reader == 0)
    {
    MyOvmsServerV3Reader = MyNotify.RegisterReader("ovmsv3", COMMAND_RESULT_VERBOSE, std::bind(OvmsServerV3ReaderCallback, _1, _2),
                                                   true, std::bind(OvmsServerV3ReaderFilterCallback, _1, _2));
    }
  else
    {
    MyNotify.RegisterReader(MyOvmsServerV3Reader, "ovmsv3", COMMAND_RESULT_VERBOSE, std::bind(OvmsServerV3ReaderCallback, _1, _2),
                            true, std::bind(OvmsServerV3ReaderFilterCallback, _1, _2));
    }

  // init event listener:
  MyEvents.RegisterEvent(TAG,"network.up", std::bind(&OvmsServerV3::NetUp, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"network.down", std::bind(&OvmsServerV3::NetDown, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"network.reconfigured", std::bind(&OvmsServerV3::NetReconfigured, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"network.mgr.init", std::bind(&OvmsServerV3::NetmanInit, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"network.mgr.stop", std::bind(&OvmsServerV3::NetmanStop, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"ticker.1", std::bind(&OvmsServerV3::Ticker1, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"ticker.60", std::bind(&OvmsServerV3::Ticker60, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"system.modem.received.ussd", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"config.changed", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"config.mounted", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"location.alert.flatbed.moved", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"location.alert.valet.bounds",  std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"server.v3.app.connected", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"server.v3.app.disconnected", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"vehicle.charge.start", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"vehicle.charge.stop", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"vehicle.charge.finished", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"vehicle.awake", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"vehicle.on", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"vehicle.off", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"vehicle.locked", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"vehicle.unlocked", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"server.v3.connected", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"ota.flash.starting", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"ota.flash.done", std::bind(&OvmsServerV3::EventListener, this, _1, _2));
  MyEvents.RegisterEvent(TAG,"ota.flash.abort", std::bind(&OvmsServerV3::EventListener, this, _1, _2));

  // read config:
  ConfigChanged(NULL);

  if (MyNetManager.m_connected_any)
    {
    Connect(); // Kick off the connection
    }
  }

OvmsServerV3::~OvmsServerV3()
  {
  MyMetrics.DeregisterListener(TAG);
  MyEvents.DeregisterEvent(TAG);
  MyNotify.ClearReader(MyOvmsServerV3Reader);
  Disconnect();
#ifdef CONFIG_OVMS_SC_JAVASCRIPT_DUKTAPE
  while (!m_duktape_jobs.empty())
    {
    // delete back to front to minimize potential completion waits
    auto job = m_duktape_jobs.back();
    m_duktape_jobs.pop_back();
    delete job;
    }
#endif
  MyEvents.SignalEvent("server.v3.stopped", NULL);
  }

void OvmsServerV3::TransmitAllMetrics()
  {
  static size_t s_next_index = 0;

  if (!m_mgconn || !StandardMetrics.ms_s_v3_connected->AsBool())
    {
    s_next_index = 0;
    return;
    }
  CountClients();

  // Locate starting metric for current index:
  OvmsMetric* m = MyMetrics.m_first;
  size_t pos = 0;
  while (m && pos < s_next_index)
    {
    m = m->m_next;
    pos++;
    }

  // If metrics list shrank (index out of range), restart from beginning:
  if (!m && s_next_index != 0)
    {
    s_next_index = 0;
    m = MyMetrics.m_first;
    pos = 0;
    }

  int sent = 0;
  while (m)
    {
    OvmsMetric* cur = m;
    m = m->m_next;

    // Only count into budget if metric is included:
    const std::string name(cur->m_name);
    const bool included = m_metrics_filter.CheckFilter(name);

    // Clear our modified slot for full-sync pass:
    cur->ClearModified(MyOvmsServerV3Modifier);

    if (included && cur->IsDefined())
      {
      TransmitMetric(cur); // applies filter again internally, harmless
      if (!m_mgconn)
        {
        s_next_index = 0;
        return;
        }
      sent++;
      }

    s_next_index++;
    // Dynamically recalculate m_max_per_call_sendall on each iteration
    if (sent >= m_max_per_call_sendall)
      break;
    }

  if (!m)
    {
    // Completed a full pass
    s_next_index = 0;
    }
  else
    {
    // More remain; hint for rapid continuation (limited by caller behavior)
    m_lasttx_sendall = 0;
    }
  }

void OvmsServerV3::TransmitModifiedMetrics()
  {
  static size_t s_mod_next_index = 0;

  if (!m_mgconn || !StandardMetrics.ms_s_v3_connected->AsBool())
    {
    s_mod_next_index = 0;
    return;
    }
  CountClients();

  // Locate starting point:
  OvmsMetric* m = MyMetrics.m_first;
  size_t pos = 0;
  while (m && pos < s_mod_next_index)
    {
    m = m->m_next;
    pos++;
    }

  // List shrank? restart:
  if (!m && s_mod_next_index != 0)
    {
    s_mod_next_index = 0;
    m = MyMetrics.m_first;
    pos = 0;
    }

  int sent = 0;
  while (m)
    {
    OvmsMetric* cur = m;
    m = m->m_next;
    // Check & clear modification flag for our modifier slot.
    if (cur->IsModifiedAndClear(MyOvmsServerV3Modifier) && cur->IsDefined())
      {
      TransmitMetric(cur);
      if (!m_mgconn)
        {
        s_mod_next_index = 0;
        return;
        }
      sent++;
      }
    // Advance scan position regardless of modification:
    s_mod_next_index++;

    // Dynamically recalculate m_max_per_call_modified on each iteration
    if (sent >= m_max_per_call_modified)
      break;
    }

  if (!m)
    {
    // Completed full pass; restart next call
    s_mod_next_index = 0;
    }
  else
    {
    m_lasttx = 0;
    }
  }

void OvmsServerV3::TransmitMetric(OvmsMetric* metric)
  {
  std::string metric_name(metric->m_name);
  if (!m_metrics_filter.CheckFilter(metric_name))
    return;

  auto mglock = MongooseLock();
  if (!m_mgconn)
    return;

  std::string topic(m_topic_prefix);
  topic.append("metric/");
  topic.append(mqtt_topic(metric_name));

  std::string val = metric->AsString();

  // When retain.depth.limit is enabled, topics with more than 7 slashes (>8 segments)
  // are published without the RETAIN flag. This is required for AWS IoT Core, which
  // rejects retained publishes on topics deeper than 8 segments.
  int qos_flags;
  if (m_retain_depth_limit)
    {
    int slash_count = (int)std::count(topic.begin(), topic.end(), '/');
    qos_flags = MG_MQTT_QOS(0) | (slash_count <= 7 ? MG_MQTT_RETAIN : 0);
    }
  else
    {
    qos_flags = MG_MQTT_QOS(0) | MG_MQTT_RETAIN;
    }

  mg_mqtt_publish(m_mgconn, topic.c_str(), NextMsgId(),
    qos_flags, val.c_str(), val.length());
  ESP_LOGV(TAG,"Tx metric %s=%s",topic.c_str(),val.c_str());
  }

void OvmsServerV3::TransmitPriorityMetrics()
  {
    // Default priority metrics (GPS + time)
    const char* s_priority_gps_metrics[] = {
      "v.p.latitude",
      "v.p.longitude",
      "v.p.altitude",
      "v.p.speed",
      "v.p.gpsspeed",
      "m.time.utc",
    };

    const size_t s_priority_gps_metrics_count =
      sizeof(s_priority_gps_metrics) / sizeof(s_priority_gps_metrics[0]);

    if (!m_mgconn || !StandardMetrics.ms_s_v3_connected->AsBool()) return;
    CountClients();

    // Helper to collect what we've already handled to avoid duplicates:
    std::vector<std::string> processed;
    auto already_processed = [&](const std::string& name) {
      return std::find(processed.begin(), processed.end(), name) != processed.end();
    };
    auto mark_processed = [&](const std::string& name) {
      processed.push_back(name);
    };

    auto send_metric_by_name = [&](const std::string& name) {
      if (!m_mgconn || name.empty() || already_processed(name)) return;
      OvmsMetric* m = MyMetrics.Find(name.c_str());
      if (!m) return;
      if (m->IsModifiedAndClear(MyOvmsServerV3Modifier) && m->IsDefined())
        TransmitMetric(m);
      mark_processed(name);
    };

    // 1) Send defaults:
    for (size_t i = 0; i < s_priority_gps_metrics_count; ++i)
      send_metric_by_name(s_priority_gps_metrics[i]);

    // 2) Add configurable extra priority metrics via IdFilter:
    //    Param: server.v3 / metrics.priority

    for (OvmsMetric* m = MyMetrics.m_first; m; m = m->m_next)
      {
      const std::string mname(m->m_name);
      if (m_metrics_priority.CheckFilter(mname))
        send_metric_by_name(mname);
      }
  }

void OvmsServerV3::TransmitImmediateMetrics()
  {
  if (!m_updatetime_immediately) return;
  if (!m_mgconn) return;
  if (!StandardMetrics.ms_s_v3_connected->AsBool()) return;

  for (OvmsMetric* m = MyMetrics.m_first; m; m = m->m_next)
    {
    if (m->IsDefined() &&
        m->IsModified(MyOvmsServerV3Modifier) &&
        m_metrics_immediately.CheckFilter(m->m_name))
      {
      m->ClearModified(MyOvmsServerV3Modifier);
      TransmitMetric(m);
      }
    }
  }

uint16_t OvmsServerV3::TransmitNotificationInfo(OvmsNotifyEntry* entry)
  {
  auto mglock = MongooseLock(1);
  if (!mglock || !m_mgconn)
    return 0;

  std::string topic(m_topic_prefix);
  topic.append("notify/info/");
  topic.append(mqtt_topic(entry->m_subtype));

  const extram::string result = entry->GetValue();

  uint16_t id = NextMsgId();
  mg_mqtt_publish(m_mgconn, topic.c_str(), id,
    MG_MQTT_QOS(1), result.c_str(), result.length());
  ESP_LOGI(TAG,"Tx notify %s=%s",topic.c_str(),result.c_str());
  return id;
  }

uint16_t OvmsServerV3::TransmitNotificationError(OvmsNotifyEntry* entry)
  {
  auto mglock = MongooseLock(1);
  if (!mglock || !m_mgconn)
    return 0;

  std::string topic(m_topic_prefix);
  topic.append("notify/error/");
  topic.append(mqtt_topic(entry->m_subtype));

  const extram::string result = entry->GetValue();

  uint16_t id = NextMsgId();
  mg_mqtt_publish(m_mgconn, topic.c_str(), id,
    MG_MQTT_QOS(1), result.c_str(), result.length());
  ESP_LOGI(TAG,"Tx notify %s=%s",topic.c_str(),result.c_str());
  return id;
  }

uint16_t OvmsServerV3::TransmitNotificationAlert(OvmsNotifyEntry* entry)
  {
  auto mglock = MongooseLock(1);
  if (!mglock || !m_mgconn)
    return 0;

  std::string topic(m_topic_prefix);
  topic.append("notify/alert/");
  topic.append(mqtt_topic(entry->m_subtype));

  const extram::string result = entry->GetValue();

  uint16_t id = NextMsgId();
  mg_mqtt_publish(m_mgconn, topic.c_str(), id,
    MG_MQTT_QOS(1), result.c_str(), result.length());
  ESP_LOGI(TAG,"Tx notify %s=%s",topic.c_str(),result.c_str());
  return id;
  }

uint16_t OvmsServerV3::TransmitNotificationData(OvmsNotifyEntry* entry)
  {
  auto mglock = MongooseLock(1);
  if (!mglock || !m_mgconn)
    return 0;

  char base[32];
  std::string topic(m_topic_prefix);
  topic.append("notify/data/");
  topic.append(mqtt_topic(entry->m_subtype));
  topic.append("/");
  topic.append(itoa(entry->m_id,base,10));
  topic.append("/");
  uint32_t now = esp_log_timestamp();
  topic.append(itoa(-((int)(now - entry->m_created) / 1000),base,10));

  // terminate payload at first LF:
  extram::string msg = entry->GetValue();
  size_t eol = msg.find('\n');
  if (eol != std::string::npos)
    msg.resize(eol);

  const char* result = msg.c_str();

  uint16_t id = NextMsgId();
  mg_mqtt_publish(m_mgconn, topic.c_str(), id,
    MG_MQTT_QOS(2), result, strlen(result));
  ESP_LOGI(TAG,"Tx notify %s=%s msgid=%d",topic.c_str(),result,id);
  return id;
  }

void OvmsServerV3::TransmitPendingNotificationsInfo()
  {
  // Find the type object
  OvmsNotifyType* info = MyNotify.GetType("info");
  if (info == NULL)
    {
    m_notify_info_pending = false;
    return;
    }

  // Find the first entry
  OvmsNotifyEntry* e = info->FirstUnreadEntry(MyOvmsServerV3Reader, 0);
  if (e == NULL)
    {
    m_notify_info_pending = false;
    return;
    }

  if (TransmitNotificationInfo(e))
    info->MarkRead(MyOvmsServerV3Reader, e);
  }

void OvmsServerV3::TransmitPendingNotificationsError()
  {
  // Find the type object
  OvmsNotifyType* error = MyNotify.GetType("error");
  if (error == NULL)
    {
    m_notify_error_pending = false;
    return;
    }

  // Find the first entry
  OvmsNotifyEntry* e = error->FirstUnreadEntry(MyOvmsServerV3Reader, 0);
  if (e == NULL)
    {
    m_notify_error_pending = false;
    return;
    }

  if (TransmitNotificationError(e))
    error->MarkRead(MyOvmsServerV3Reader, e);
  }

void OvmsServerV3::TransmitPendingNotificationsAlert()
  {
  // Find the type object
  OvmsNotifyType* alert = MyNotify.GetType("alert");
  if (alert == NULL)
    {
    m_notify_alert_pending = false;
    return;
    }

  // Find the first entry
  OvmsNotifyEntry* e = alert->FirstUnreadEntry(MyOvmsServerV3Reader, 0);
  if (e == NULL)
    {
    m_notify_alert_pending = false;
    return;
    }

  if (TransmitNotificationAlert(e))
    alert->MarkRead(MyOvmsServerV3Reader, e);
  }

void OvmsServerV3::TransmitPendingNotificationsData()
  {
  if (m_notify_data_waitcomp != 0) return;

  // Find the type object
  OvmsNotifyType* data = MyNotify.GetType("data");
  if (data == NULL)
    {
    m_notify_data_pending = false;
    return;
    }

  // Find the first entry
  OvmsNotifyEntry* e = data->FirstUnreadEntry(MyOvmsServerV3Reader, 0);
  if (e == NULL)
    {
    m_notify_data_pending = false;
    return;
    }

  uint16_t txid = TransmitNotificationData(e);
  if (txid)
    {
    // wait for ack:
    m_notify_data_waittype = data;
    m_notify_data_waitentry = e;
    m_notify_data_waitcomp = txid;
    m_notify_data_pending = false;
    }
  else
    {
    // retry:
    m_notify_data_pending = true;
    }
  }

void OvmsServerV3::IncomingMsg(std::string topic, std::string payload)
  {
  if (topic.compare(0,m_topic_prefix.length(),m_topic_prefix)!=0)
    return;

  topic = topic.substr(m_topic_prefix.length());
  if (topic.compare(0,7,"client/")!=0)
    return;

  topic = topic.substr(7);
  size_t delim = topic.find('/');
  if (delim == std::string::npos)
    return;

  std::string clientid = topic.substr(0,delim);
  topic = topic.substr(delim+1);

  if (topic == "active")
    {
    if ((payload.empty())||(payload=="0"))
      RemoveClient(clientid);
    else
      AddClient(clientid);
    }
  else if (topic.compare(0,8,"command/")==0)
    {
    std::string id = topic.substr(8);
    RunCommand(clientid, id, payload);
    }
  else if (topic.compare(0,10,"jscommand/")==0)
    {
    std::string id = topic.substr(10);
    RunJavascriptCommand(clientid, id, payload);
    }
  else if (topic.compare(0,8,"request/")==0)
    {
    std::string req = topic.substr(8);
    if (req == "metric")
      ProcessClientMetricRequest(clientid, payload);
    else if (req == "config")
      ProcessClientConfigRequest(clientid, payload);
    }
  }

void OvmsServerV3::IncomingPubRec(uint16_t id)
  {
  // Mongoose event handler, MongooseLock already set
  ESP_LOGD(TAG,"IncomingPubRec msgid=%d", id);
  mg_mqtt_pubrel(m_mgconn, id);
  if ((id == m_notify_data_waitcomp)&&
      (m_notify_data_waittype != NULL)&&
      (m_notify_data_waitentry != NULL))
    {
    m_notify_data_waittype->MarkRead(MyOvmsServerV3Reader, m_notify_data_waitentry);
    m_notify_data_waitcomp = 0;
    m_notify_data_waittype = NULL;
    m_notify_data_waitentry = NULL;
    m_notify_data_pending = true;
    TransmitPendingNotificationsData();
    }
  }

void OvmsServerV3::IncomingEvent(std::string event, void* data)
  {
  if (!m_mgconn) return;
  if (!StandardMetrics.ms_s_v3_connected->AsBool()) return;
  if (m_ota_paused && event.compare(0, 10, "ota.flash.") != 0) return;

  // Queue the event for the next TransmitEvents() run (MG_EV_POLL):
  const char* msg = strdup(event.c_str());
  assert(msg != NULL); // abort on out of memory
  if (xQueueSend(m_eventqueue, &msg, 0) != pdPASS)
    {
    ESP_LOGW(TAG, "IncomingEvent: event '%s' lost, queue full", msg);
    free((void*)msg);
    }
  }

void OvmsServerV3::TransmitEvents()
  {
  const char* msg;
  std::string topic, event;

  // Mongoose lock not needed here for now, as this is only called from MG_EV_POLL
  //auto mglock = MongooseLock();

  bool connected = (m_mgconn && StandardMetrics.ms_s_v3_connected->AsBool());

  while (xQueueReceive(m_eventqueue, &msg, 0) == pdTRUE)
    {
    event.assign(msg);
    free((void*)msg);
    if (!connected) continue;

    topic = m_topic_prefix;
    topic.append("event");

    // Legacy: publish event name on fixed topic
    if (m_legacy_event_topic)
      {
      mg_mqtt_publish(m_mgconn, topic.c_str(), NextMsgId(),
        MG_MQTT_QOS(0), event.c_str(), event.length());
      }

    // Publish MQTT style event topic, payload reserved for event data serialization:
    topic.append("/");
    topic.append(mqtt_topic(event));
    mg_mqtt_publish(m_mgconn, topic.c_str(), NextMsgId(),
      MG_MQTT_QOS(0), "", 0);

    ESP_LOGV(TAG,"Tx event %s",event.c_str());
    }
  }

void OvmsServerV3::ClearEventQueue()
  {
  const char* msg;
  while (xQueueReceive(m_eventqueue, &msg, 0) == pdTRUE)
    {
    free((void*)msg);
    }
  }


void OvmsServerV3::RunCommand(std::string client, std::string id, std::string command)
  {
  ESP_LOGI(TAG,"Run command: %s",command.c_str());

  BufferedShell* bs = new BufferedShell(false, COMMAND_RESULT_NORMAL);
  bs->SetSecure(true); // this is an authorized channel
  bs->ProcessChars(command.c_str(), command.length());
  bs->ProcessChar('\n');
  std::string val; bs->Dump(val);
  delete bs;

  auto mglock = MongooseLock();
  if (!m_mgconn) return;

  std::string topic(m_topic_prefix);
  topic.append("client/");
  topic.append(client);
  topic.append("/response/");
  topic.append(id);
  mg_mqtt_publish(m_mgconn, topic.c_str(), NextMsgId(),
    MG_MQTT_QOS(1), val.c_str(), val.length());
  }


void OvmsServerV3::RunJavascriptCommand(std::string client, std::string id, std::string command)
  {
  ESP_LOGI(TAG, "Run Javascript command: %s", command.c_str());
  std::string error = "ERROR: ";

  #ifndef CONFIG_OVMS_SC_JAVASCRIPT_DUKTAPE
    error += "No JavaScript support in firmware";
  #else
    if (!MyDuktape.DukTapeAvailable())
      {
      error += "JavaScript engine not started";
      }
    else
      {
      // Prepare async Javascript execution:
      auto job = new DuktapeEvalJob(command, id, client);
      if (!job)
        {
        error += "Out of memory";
        }
      else if (!job->Dispatch(pdMS_TO_TICKS(50)))
        {
        error += "Duktape queue overflow";
        delete job;
        }
      else
        {
        // The command has been queued for execution by the Duktape task,
        // MG_EV_POLL → CheckDuktapeJobsCompleted() handles sending the result
        ESP_LOGD(TAG, "DuktapeEvalJob client '%s' ID '%s' command '%s' queued",
          client.c_str(), id.c_str(), command.c_str());
        m_duktape_jobs.push_back(job);
        return;
        }
      }
  #endif

  // send error:
  std::string topic(m_topic_prefix);
  topic.append("client/");
  topic.append(client);
  topic.append("/jsresponse/");
  topic.append(id);
  mg_mqtt_publish(m_mgconn, topic.c_str(), NextMsgId(), MG_MQTT_QOS(1), error.c_str(), error.length());
  }

#ifdef CONFIG_OVMS_SC_JAVASCRIPT_DUKTAPE

void OvmsServerV3::CheckDuktapeJobsCompleted()
  {
  auto it = m_duktape_jobs.begin();
  while (it != m_duktape_jobs.end())
    {
    DuktapeEvalJob *job = *it;
    if (job->CheckComplete())
      {
      std::string client = job->GetClient();
      std::string id = job->GetID();
      std::string output = job->GetOutput();
      ESP_LOGD(TAG, "DuktapeEvalJob client '%s' ID '%s' complete", client.c_str(), id.c_str());
      // send response:
      std::string topic(m_topic_prefix);
      topic.append("client/");
      topic.append(client);
      topic.append("/jsresponse/");
      topic.append(id);
      mg_mqtt_publish(m_mgconn, topic.c_str(), NextMsgId(), MG_MQTT_QOS(1),
        output.c_str(), output.length());
      // done:
      delete job;
      it = m_duktape_jobs.erase(it);
      }
    else
      {
      //ESP_LOGV(TAG, "DuktapeEvalJob ID '%s' waiting", job->GetID().c_str());
      ++it;
      }
    }
  }

#endif // CONFIG_OVMS_SC_JAVASCRIPT_DUKTAPE


void OvmsServerV3::AddClient(std::string id)
  {
  auto k = m_clients.find(id);
  if (k == m_clients.end())
    {
    // Create a new client
    m_clients[id] = monotonictime + 120;
    ESP_LOGI(TAG,"MQTT client %s has connected",id.c_str());
    }
  else
    {
    // Update existing client
    k->second = monotonictime + 120;
    }
  CountClients();
  }

void OvmsServerV3::RemoveClient(std::string id)
  {
  auto k = m_clients.find(id);
  if (k != m_clients.end())
    {
    // Remove the specified client
    m_clients.erase(k);
    ESP_LOGI(TAG,"MQTT client %s has disconnected",id.c_str());
    CountClients();
    }
  }

void OvmsServerV3::CountClients()
  {
  for (auto it = m_clients.begin(); it != m_clients.end();)
    {
    if (it->second < monotonictime)
      {
      // Expired, so delete it...
      ESP_LOGI(TAG,"MQTT client %s has timed out",it->first.c_str());
      it = m_clients.erase(it);
      }
    else
      {
      it++;
      }
    }

  int nc = m_clients.size();
  StandardMetrics.ms_s_v3_peers->SetValue(nc);
  if (nc > m_peers)
    ESP_LOGI(TAG, "One or more peers have connected");
  if ((nc == 0)&&(m_peers != 0))
    {
    MyEvents.SignalEvent("server.v3.app.disconnected",NULL);
    MyEvents.SignalEvent("app.disconnected",NULL);
    }
  else if ((nc > 0)&&(nc != m_peers))
    {
    MyEvents.SignalEvent("server.v3.app.connected",NULL);
    MyEvents.SignalEvent("app.connected",NULL);
    }
  if (nc != m_peers)
    m_lasttx = 0; // Our peers have changed, so force a transmission of status messages

  m_peers = nc;
  }

void OvmsServerV3::Connect()
  {
  if (!m_connection_available)
    {
    ESP_LOGE(TAG, "No connection available, waiting for network");
    m_connretry = 10;
    m_connection_counter = 0;
    return;
    }
  m_msgid = 1;
  m_vehicleid = MyConfig.GetParamValue("vehicle", "id");
  m_server = MyConfig.GetParamValue("server.v3", "server");
  m_user = MyConfig.GetParamValue("server.v3", "user");
  m_password = MyConfig.GetParamValue("password", "server.v3");
  m_port = MyConfig.GetParamValue("server.v3", "port");
  m_tls = MyConfig.GetParamValueBool("server.v3","tls", false);

  m_clientid = MyConfig.GetParamValue("server.v3", "clientid");
  if (m_clientid.empty())
    {
    m_clientid = m_vehicleid;
    }

  m_topic_prefix = MyConfig.GetParamValue("server.v3", "topic.prefix", "");
  if(m_topic_prefix.empty())
    {
    m_topic_prefix = std::string("ovms/");
    m_topic_prefix.append(m_user);
    m_topic_prefix.append("/");

    if(!m_vehicleid.empty())
      {
      m_topic_prefix.append(m_vehicleid);
      m_topic_prefix.append("/");
      }
    }

  m_will_topic = std::string(m_topic_prefix);
  m_will_topic.append("metric/s/v3/connected");

  m_conn_topics.clear();
  m_conn_topics.reserve(5);
  m_conn_topics.push_back(m_topic_prefix + "client/+/active");
  m_conn_topics.push_back(m_topic_prefix + "client/+/command/+");
  m_conn_topics.push_back(m_topic_prefix + "client/+/request/metric");
  m_conn_topics.push_back(m_topic_prefix + "client/+/request/config");
  m_conn_topics.push_back(m_topic_prefix + "client/+/jscommand/+");

  if (m_port.empty())
    {
    m_port = (m_tls)?"8883":"1883";
    }

  ESP_LOGI(TAG, "Connection is %s:%s %s/%s topic %s",
    m_server.c_str(), m_port.c_str(),
    m_clientid.c_str(), m_user.c_str(),
    m_topic_prefix.c_str());

  if (m_server.empty())
    {
    SetStatus("Error: Parameter server.v3/server must be defined", true, WaitReconnect);
    m_connretry = 20; // Try again in 20 seconds...
    m_connection_counter = 0;
    return;
    }

  if (m_mgconn)
    Disconnect();

  SetStatus("Connecting...", false, Connecting);

  std::string host = m_server;
  if (m_server.find(':') == std::string::npos)
    {
    struct in_addr addr4;
    if (inet_aton(m_server.c_str(), &addr4) == 0)
      {
      struct addrinfo hints, *res = NULL;
      memset(&hints, 0, sizeof(hints));
      hints.ai_family = AF_INET;
      hints.ai_socktype = SOCK_STREAM;
      if (getaddrinfo(m_server.c_str(), NULL, &hints, &res) == 0 && res != NULL)
        {
        struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
        char ipbuf[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf)))
          host = ipbuf;
        freeaddrinfo(res);
        }
      else
        {
        if (res) freeaddrinfo(res);
        ESP_LOGE(TAG, "DNS lookup failed for %s", m_server.c_str());
        SetStatus("Error: DNS lookup failed", true, WaitReconnect);
        m_connretry = 30;
        m_connection_counter = 0;
        return;
        }
      }
    }
  std::string address(host);
  address.append(":");
  address.append(m_port);

  auto mglock = MongooseLock();
  struct mg_mgr* mgr = MyNetManager.GetMongooseMgr();
  if (!mgr)
    {
    SetStatus("Error: network manager not available", true, WaitReconnect);
    m_connretry = 20; // Try again in 20 seconds...
    m_connection_counter = 0;
    return;
    }

  ClearEventQueue(); // clear outdated events potentially received during disconnect

  struct mg_connect_opts opts;
  const char* err;
  memset(&opts, 0, sizeof(opts));
  opts.error_string = &err;
  if (m_tls)
    {
#if CONFIG_MG_ENABLE_SSL
    opts.ssl_ca_cert = MyOvmsTLS.GetTrustedList();
    opts.ssl_server_name = m_server.c_str();
    if (path_exists("/store/tls/serverv3_client.crt") && path_exists("/store/tls/serverv3_client.key"))
      {
      opts.ssl_cert = "/store/tls/serverv3_client.crt";
      opts.ssl_key  = "/store/tls/serverv3_client.key";
      ESP_LOGI(TAG, "Using MQTT mTLS client certificate authentication");
      }
#else
    ESP_LOGE(TAG, "mg_connect(%s) failed: SSL support disabled", address.c_str());
    SetStatus("Error: Connection failed (SSL support disabled)", true, Undefined);
    return;
#endif
    }
  if ((m_mgconn = mg_connect_opt(mgr, address.c_str(), OvmsServerV3MongooseCallback, opts)) == NULL)
    {
    ESP_LOGE(TAG, "mg_connect(%s) failed: %s", address.c_str(), err);
    m_connretry = 20; // Try again in 20 seconds...
    m_connection_counter = 0;
    return;
    }

  if (m_last_rx == 0) m_last_rx = monotonictime;
  m_connretry = m_updatetime_probe; // Timeout for the connection attempt
  return;
  }

void OvmsServerV3::Disconnect()
  {
  auto mglock = MongooseLock();
  if (m_mgconn)
    {
    m_mgconn->flags |= MG_F_CLOSE_IMMEDIATELY;
    m_mgconn = NULL;
    ClearEventQueue();
    SetStatus("Disconnected from OVMS Server V3", false, Disconnected);
    }
  if (m_connretry > 0) m_connretry = 0;
  m_last_rx = 0;
  m_connected_since = 0;
  m_probe_sent = false;
  StandardMetrics.ms_s_v3_connected->SetValue(false);
  StandardMetrics.ms_s_v3_peers->SetValue(0);
  }

void OvmsServerV3::NoteReceive()
  {
  m_last_rx = monotonictime;
  m_connretry = 0;
  m_probe_sent = false;
  }

uint16_t OvmsServerV3::NextMsgId()
  {
  // skip id 0:
  if (m_msgid == 0) m_msgid = 1;
  return m_msgid++;
  }

void OvmsServerV3::SetStatus(const char* status, bool fault /*=false*/, State newstate /*=Undefined*/)
  {
  if (fault)
    ESP_LOGE(TAG, "Status: %s", status);
  else
    ESP_LOGI(TAG, "Status: %s", status);
  m_status = status;
  if (newstate != Undefined && newstate != m_state)
    {
    m_state = newstate;
    if (m_state == OvmsServerV3::Connected)
      {
      m_connected_since = monotonictime;
      m_last_rx = m_connected_since;
      m_probe_sent = false;
      }
    else
      {
      m_connected_since = 0;
      m_last_rx = 0;
      m_probe_sent = false;
      }
    switch (m_state)
      {
      case OvmsServerV3::WaitNetwork:
        MyEvents.SignalEvent("server.v3.waitnetwork", (void*)m_status.c_str(), m_status.length()+1);
        break;
      case OvmsServerV3::ConnectWait:
        MyEvents.SignalEvent("server.v3.connectwait", (void*)m_status.c_str(), m_status.length()+1);
        break;
      case OvmsServerV3::Connecting:
        MyEvents.SignalEvent("server.v3.connecting", (void*)m_status.c_str(), m_status.length()+1);
        break;
      case OvmsServerV3::Authenticating:
        MyEvents.SignalEvent("server.v3.authenticating", (void*)m_status.c_str(), m_status.length()+1);
        break;
      case OvmsServerV3::Connected:
        MyEvents.SignalEvent("server.v3.connected", (void*)m_status.c_str(), m_status.length()+1);
        break;
      case OvmsServerV3::Disconnected:
        MyEvents.SignalEvent("server.v3.disconnected", (void*)m_status.c_str(), m_status.length()+1);
        break;
      case OvmsServerV3::WaitReconnect:
        MyEvents.SignalEvent("server.v3.waitreconnect", (void*)m_status.c_str(), m_status.length()+1);
        break;
      default:
        break;
      }
    }
  }

void OvmsServerV3::MetricModified(OvmsMetric* metric)
  {
  if (metric == NULL) return;
  if (!m_updatetime_immediately) return;
  if (!m_mgconn) return;
  if (!StandardMetrics.ms_s_v3_connected->AsBool()) return;

  if (metric->IsDefined() &&
      metric->IsModified(MyOvmsServerV3Modifier) &&
      m_metrics_immediately.CheckFilter(metric->m_name))
    {
    m_have_immediately = true;
    // TransmitMetric() done by OvmsServerV3MongooseCallback(MG_EV_POLL)
    }
  }

bool OvmsServerV3::NotificationFilter(OvmsNotifyType* type, const char* subtype)
  {
  // Filter our own auth failure notifications (queued entries would be sent after fixing the credentials):
  if (subtype && strcmp(subtype, "server.v3.auth.failure") == 0)
    return false;

  // Accept these notifications types:
  if (strcmp(type->m_name, "info") == 0 ||
      strcmp(type->m_name, "error") == 0 ||
      strcmp(type->m_name, "alert") == 0 ||
      strcmp(type->m_name, "data") == 0)
    return true;
  else
    return false;
  }

bool OvmsServerV3::IncomingNotification(OvmsNotifyType* type, OvmsNotifyEntry* entry)
  {
  if (strcmp(type->m_name,"info")==0)
    {
    // Info notifications
    if (!StandardMetrics.ms_s_v3_connected->AsBool() || m_ota_paused)
      {
      m_notify_info_pending = true;
      return false;
      }
    uint16_t txid = TransmitNotificationInfo(entry);
    if (!txid) m_notify_info_pending = true;
    return (txid != 0);
    }
  else if (strcmp(type->m_name,"error")==0)
    {
    // Error notification
    if (!StandardMetrics.ms_s_v3_connected->AsBool() || m_ota_paused)
      {
      m_notify_error_pending = true;
      return false;
      }
    uint16_t txid = TransmitNotificationError(entry);
    if (!txid) m_notify_error_pending = true;
    return (txid != 0);
    }
  else if (strcmp(type->m_name,"alert")==0)
    {
    // Alert notifications
    if (!StandardMetrics.ms_s_v3_connected->AsBool() || m_ota_paused)
      {
      m_notify_alert_pending = true;
      return false;
      }
    uint16_t txid = TransmitNotificationAlert(entry);
    if (!txid) m_notify_alert_pending = true;
    return (txid != 0);
    }
  else if (strcmp(type->m_name,"data")==0)
    {
    // Data notifications
    if (!StandardMetrics.ms_s_v3_connected->AsBool()) return false;
    m_notify_data_pending = true;
    return false; // We just flag it for later transmission
    }
  else
    return true; // Mark it read, as no interest to us
  }

void OvmsServerV3::EventListener(std::string event, void* data)
  {
  int64_t now = StandardMetrics.ms_m_monotonic->AsInt();
  if (event == "ota.flash.starting")
    {
    m_ota_paused = true;
    return;
    }
  if (event == "ota.flash.done" || event == "ota.flash.abort")
    {
    m_ota_paused = false;
    m_last_rx = now;
    m_probe_sent = false;
    return;
    }
  if (event == "config.changed" || event == "config.mounted")
    {
    ConfigChanged((OvmsConfigParam*) data);
    }
  if (event == "location.alert.flatbed.moved" || event == "location.alert.valet.bounds" ||
      event == "vehicle.charge.start" || event == "vehicle.charge.stop" ||
      event == "vehicle.charge.finished" || event == "vehicle.awake" ||
      event == "vehicle.on" || event == "vehicle.off" ||           
      event == "vehicle.locked" || event == "vehicle.unlocked" ||
      event == "server.v3.app.disconnected")
    {
    if (!StandardMetrics.ms_s_v3_connected->AsBool() || m_ota_paused) return;
    m_lasttx_priority = now;
    m_lasttx = now;
    TransmitModifiedMetrics();
    }
  if (event == "server.v3.app.connected" || event == "server.v3.connected")
    {
    if (!StandardMetrics.ms_s_v3_connected->AsBool() || m_ota_paused) return;
    
    if ( (now - m_lasttx_sendall) > 30 )
      {
      m_lasttx_sendall = now;
      m_lasttx_priority = now;
      m_lasttx = now;
      TransmitAllMetrics();
      }
    else if ( (now - m_lasttx) > 20 )
      {
      m_lasttx_priority = now;
      m_lasttx = now;
      TransmitModifiedMetrics();
      }
    }
  }

/**
 * ConfigChanged: read new configuration
 *  - param: NULL = read all configurations
 */
void OvmsServerV3::ConfigChanged(OvmsConfigParam* param)
  {
  bool do_reconnect = false;

  // as we're also called from the constructor, ensure exclusive config access:
  auto cfglock = MyConfig.Lock();

  if (param == NULL)
    param = MyConfig.CachedParam("server.v3");

  if (param->GetName() == "server.v3")
    {
    m_updatetime_connected = param->GetValueInt("updatetime.connected", 10);
    m_updatetime_idle = param->GetValueInt("updatetime.idle", 600);
    m_updatetime_on = param->GetValueInt("updatetime.on", 5);
    m_updatetime_awake = param->GetValueInt("updatetime.awake", 60);
    m_updatetime_charging = param->GetValueInt("updatetime.charging", 10);
    m_updatetime_sendall = param->GetValueInt("updatetime.sendall", 1200);
    m_updatetime_keepalive = param->GetValueInt("updatetime.keepalive", 29*60);
    m_updatetime_probe = param->GetValueInt("updatetime.probe", 60);
    if (m_updatetime_probe < 10) m_updatetime_probe = 10;
    m_liveness_enabled = param->GetValueBool("liveness.enabled", false);
    m_legacy_event_topic = param->GetValueBool("events.legacy_topic", true);
    m_retain_depth_limit = param->GetValueBool("retain.depth.limit", false);
    m_updatetime_priority = param->GetValueBool("updatetime.priority", false);
    m_updatetime_immediately = param->GetValueBool("updatetime.immediately", false);
    m_max_per_call_sendall = param->GetValueInt("queue.sendall", 100);
    if (m_max_per_call_sendall < 1) m_max_per_call_sendall = 1;
    m_max_per_call_modified = param->GetValueInt("queue.modified", 150);
    if (m_max_per_call_modified < 1) m_max_per_call_modified = 1;

    m_metrics_filter.LoadFilters(param->GetValue("metrics.include"),
                                param->GetValue("metrics.exclude"));
    m_metrics_priority.LoadFilters(param->GetValue("metrics.priority"),
                                  param->GetValue("metrics.exclude"));
    m_metrics_immediately.LoadFilters(param->GetValue("metrics.include.immediately"),
                                      param->GetValue("metrics.exclude.immediately"));
    // New configurable timings:
    m_conn_stable_wait = param->GetValueInt("conn.stable_wait", 10);
    if (m_conn_stable_wait < 3) m_conn_stable_wait = 3;
    m_conn_jitter_max  = param->GetValueInt("conn.jitter.max", 5);
    if (m_conn_jitter_max < 0) m_conn_jitter_max = 0;

    // Check for changes that need a reconnect:
    if (param->GetValue("server") != m_server ||
        param->GetValue("port") != m_port ||
        param->GetValueBool("tls") != m_tls ||
        param->GetValue("user") != m_user ||
        param->GetValue("clientid") != m_clientid ||
        param->GetValue("topic.prefix") != m_topic_prefix)
      {
      do_reconnect = true;
      }
    }

  else if (param->GetName() == "password")
    {
    // Check for changes that need a reconnect:
    if (param->GetValue("server.v3") != m_password)
      {
      do_reconnect = true;
      }
    }

  if (do_reconnect && (m_mgconn || m_connretry < 0))
    {
    Disconnect();
    if (m_connretry < 0) m_connretry = 2;
    SetStatus("Server/credentials changed, reconnecting...", false, WaitReconnect);
    }
  }

void OvmsServerV3::NetUp(std::string event, void* data)
  {
  // workaround for wifi AP mode startup (manager up before interface)
  if ((m_mgconn == NULL) && MyNetManager.MongooseRunning() && (m_connretry >= 0))
    {
    ESP_LOGI(TAG, "Network is up, so attempt network connection");
    Connect(); // Kick off the connection
    }
  }

void OvmsServerV3::NetDown(std::string event, void* data)
  {
  if (m_mgconn)
    {
    ESP_LOGI(TAG, "Network is down, so disconnect network connection");
    Disconnect();
    }
  }

void OvmsServerV3::NetReconfigured(std::string event, void* data)
  {
  if (m_connretry >= 0)
    {
    ESP_LOGI(TAG, "Network was reconfigured: disconnect, and reconnect in 10 seconds");
    Disconnect();
    m_connretry = 10;
    m_connection_counter = 0;
    }
  }

void OvmsServerV3::NetmanInit(std::string event, void* data)
  {
  if ((m_mgconn == NULL) && (MyNetManager.m_connected_any) && (m_connretry >= 0))
    {
    ESP_LOGI(TAG, "Network is up, so attempt network connection");
    Connect(); // Kick off the connection
    }
  }

void OvmsServerV3::NetmanStop(std::string event, void* data)
  {
  if (m_mgconn)
    {
    ESP_LOGI(TAG, "Network is down, so disconnect network connection");
    Disconnect();
    }
  }

void OvmsServerV3::LivenessCheck()
  {
  if (!m_liveness_enabled || m_ota_paused || !m_mgconn || !StandardMetrics.ms_s_v3_connected->AsBool())
    return;

  int64_t now = StandardMetrics.ms_m_monotonic->AsInt();
  if (m_last_rx == 0)
    {
    m_last_rx = now;
    return;
    }

  const int64_t silence = now - m_last_rx;
  if (silence < m_updatetime_probe)
    {
    m_probe_sent = false;
    return;
    }

  if (!m_probe_sent)
    {
    auto mglock = MongooseLock(pdMS_TO_TICKS(1000));
    if (mglock && m_mgconn)
      {
      ESP_LOGV(TAG, "No inbound MQTT traffic for %llds, sending ping", (long long)silence);
      mg_mqtt_ping(m_mgconn);
      m_probe_sent = true;
      }
    return;
    }

  if (silence >= (m_updatetime_probe + 30))
    {
    ESP_LOGE(TAG, "MQTT liveness timeout after %llds with no inbound traffic, reconnecting",
             (long long)silence);
    Disconnect();
    SetStatus("Liveness timeout, reconnecting", true, WaitReconnect);
    m_connretry = 30;
    m_connection_counter = 0;
    }
  }

void OvmsServerV3::Ticker1(std::string event, void* data)
  {
  bool net_connected = StdMetrics.ms_m_net_connected->AsBool();
  bool net_ip        = StdMetrics.ms_m_net_ip->AsBool();
  bool net_good_sq   = true;
  if (StdMetrics.ms_m_net_good_sq->IsDefined())
    net_good_sq = StdMetrics.ms_m_net_good_sq->AsBool();

  m_connection_available = (net_connected && net_ip && net_good_sq);

  // Reset jitter & counters when network lost
  if (!m_connection_available)
    {
    if (m_mgconn)
      {
      ESP_LOGW(TAG,"Network lost (connected=%d ip=%d gSQ=%d) → disconnect",
               (int)net_connected,(int)net_ip,(int)net_good_sq);
      Disconnect();
      m_connretry = 10;
      }
    if (m_connection_counter != 0 || m_connect_jitter != -1)
      ESP_LOGD(TAG,"Reset counters (counter=%d jitter=%d)", m_connection_counter, m_connect_jitter);
    m_connection_counter = 0;
    m_connect_jitter = -1;
    }
  else
    {
    // Choose jitter once when network first becomes stable
    if (m_connection_counter == 0 && m_connect_jitter == -1)
      {
      m_connect_jitter = (m_conn_jitter_max > 0) ? (esp_random() % (m_conn_jitter_max+1)) : 0;
      ESP_LOGI(TAG,"Pick jitter=%d (stable_wait=%d)", m_connect_jitter, m_conn_stable_wait);
      }

    if (m_connection_counter < (m_conn_stable_wait + m_connect_jitter))
      {
      m_connection_counter++;
      }
    }

  // Attempt connect only when:
  //  - no retry countdown active & retry not inhibited
  //  - stable period + jitter reached
  // Initial connect countdown
  if (m_connretry == 0 &&
      m_connection_counter >= (m_conn_stable_wait + m_connect_jitter) &&
      !StandardMetrics.ms_s_v3_connected->AsBool() &&
      m_mgconn == NULL)
    {
    ESP_LOGI(TAG,"Attempt connect: counter=%d need=%d jitter=%d",
              m_connection_counter, m_conn_stable_wait + m_connect_jitter, m_connect_jitter);
    Connect();
    return;
    }

  // Retry backoff countdown
  if (m_connretry > 0)
    {
    m_connretry--;
    ESP_LOGD(TAG, "Retry countdown: %d (counter=%d jitter=%d stable_wait=%d)",
             m_connretry, m_connection_counter, m_connect_jitter, m_conn_stable_wait);
    if (m_connretry == 0)
      {
      if (m_mgconn)
        {
        ESP_LOGW(TAG, "Connection timeout, reconnecting");
        Disconnect();
        SetStatus("Connection timeout, reconnecting", true, WaitReconnect);
        m_connretry = 30;
        m_connection_counter = 0;
        return;
        }
      if (m_connection_counter >= (m_conn_stable_wait + (m_connect_jitter<0?0:m_connect_jitter)))
        {
        ESP_LOGI(TAG, "Retry timer elapsed -> reconnect (counter=%d jitter=%d)",
                 m_connection_counter, m_connect_jitter);
        // If desired, pick a new jitter value for retries:
        if (m_conn_jitter_max > 0 && m_connect_jitter >= 0)
          {
          m_connect_jitter = esp_random() % (m_conn_jitter_max + 1);
          ESP_LOGD(TAG, "Re-pick jitter for retry: %d", m_connect_jitter);
          }
        Connect();
        return;
        }
      }
    }

  if (StandardMetrics.ms_s_v3_connected->AsBool())
    {
    if (m_ota_paused)
      return;
    LivenessCheck();
    bool carawake = StandardMetrics.ms_v_env_awake->AsBool();
    bool caron = StandardMetrics.ms_v_env_on->AsBool();
    bool carcharging = StandardMetrics.ms_v_charge_inprogress->AsBool();
    int64_t now = StandardMetrics.ms_m_monotonic->AsInt();
    int next = m_updatetime_idle;
    if (caron)
      next = m_updatetime_on;
    else if (carcharging)
      next = m_updatetime_charging;
    else if (m_peers > 0)
      next = m_updatetime_connected;
    else if (carawake)
      next = m_updatetime_awake;

    if (m_sendall)
      {
      auto mglock = MongooseLock();
      ESP_LOGI(TAG, "Subscribe to MQTT topics");
      struct mg_mqtt_topic_expression topics[m_conn_topics.size()];
      for (int k=0;k<m_conn_topics.size();k++)
        {
        topics[k].topic = m_conn_topics[k].c_str();
        topics[k].qos = 1;
        }
      mg_mqtt_subscribe(m_mgconn, topics, m_conn_topics.size(), NextMsgId());

      ESP_LOGI(TAG, "Transmit all metrics");
      m_lasttx_sendall = now;
      m_lasttx_priority = now;
      m_lasttx = now;
      m_sendall = false;
      TransmitAllMetrics();
      }

    if (m_notify_info_pending)  TransmitPendingNotificationsInfo();
    if (m_notify_error_pending) TransmitPendingNotificationsError();
    if (m_notify_alert_pending) TransmitPendingNotificationsAlert();
    if (m_notify_data_pending && m_notify_data_waitcomp==0)
      TransmitPendingNotificationsData();
      
    if ((m_lasttx_sendall == 0) || (now > (m_lasttx_sendall + m_updatetime_sendall)))
      {
      //ESP_LOGI(TAG, "Transmit all metrics");
      m_lasttx_sendall = now;
      m_lasttx_priority = now;
      m_lasttx = now;
      TransmitAllMetrics();
      }
    else if ((m_lasttx_priority==0) || (m_updatetime_priority && carawake && (now > (m_lasttx_priority + m_updatetime_on))))
      {
      //ESP_LOGI(TAG, "Transmit priority metrics");
      m_lasttx_priority = now;
      TransmitPriorityMetrics();
      }
    else if ((m_lasttx==0) || (now > (m_lasttx + next)))
      {
      //ESP_LOGI(TAG, "Transmit modified metrics");
      m_lasttx = now;
      TransmitModifiedMetrics();
      }
    }
  }

void OvmsServerV3::RequestUpdate(const char* requested)
  {
  if (requested == NULL) return;
  if (strcmp(requested, "all") == 0)
    {
    m_lasttx_sendall = 0;
    }
  else if (strcmp(requested, "priority") == 0)
    {
    m_lasttx_priority = 0;
    }
  else if (strcmp(requested, "modified") == 0)
    {
    m_lasttx = 0;
    }
  }

void OvmsServerV3::Ticker60(std::string event, void* data)
  {
  CountClients();
  }

void OvmsServerV3::SetPowerMode(PowerMode powermode)
  {
  m_powermode = powermode;
  switch (powermode)
    {
    case On:
      break;
    case Sleep:
      break;
    case DeepSleep:
      break;
    case Off:
      break;
    default:
      break;
    }
  }

void ovmsv3_start(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  if (MyOvmsServerV3 == NULL)
    {
    writer->puts("Launching OVMS Server V3 connection (oscv3)");
    MyOvmsServerV3 = new OvmsServerV3("oscv3");
    }
  else
    {
    writer->puts("OVMS v3 server has already been started");
    }
  }

void ovmsv3_stop(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  if (MyOvmsServerV3 != NULL)
    {
    writer->puts("Stopping OVMS Server V3 connection (oscv3)");
    OvmsServerV3 *instance = MyOvmsServerV3;
    MyOvmsServerV3 = NULL;
    delete instance;
    }
  else
    {
    writer->puts("OVMS v3 server has not been started");
    }
  }

void ovmsv3_status(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  if (MyOvmsServerV3 == NULL)
    {
    writer->puts("OVMS v3 server has not been started");
    }
  else
    {
    switch (MyOvmsServerV3->m_state)
      {
      case OvmsServerV3::WaitNetwork:
        writer->puts("State: Waiting for network connectivity");
        break;
      case OvmsServerV3::ConnectWait:
        writer->printf("State: Waiting to connect (%d second(s) remaining)\n",MyOvmsServerV3->m_connretry);
        break;
      case OvmsServerV3::Connecting:
        writer->puts("State: Connecting...");
        break;
      case OvmsServerV3::Authenticating:
        writer->puts("State: Authenticating...");
        break;
      case OvmsServerV3::Connected:
        writer->puts("State: Connected");
        break;
      case OvmsServerV3::Disconnected:
        writer->puts("State: Disconnected");
        break;
      case OvmsServerV3::WaitReconnect:
        writer->printf("State: Waiting to reconnect (%d second(s) remaining)\n",MyOvmsServerV3->m_connretry);
        break;
      default:
        writer->puts("State: undetermined");
        break;
      }
    writer->printf("       %s\n",MyOvmsServerV3->m_status.c_str());
    if (MyOvmsServerV3->m_connected_since > 0)
      {
      writer->printf("       Connected since: %llds ago\n",
                     (long long)(monotonictime - MyOvmsServerV3->m_connected_since));
      }
    if (MyOvmsServerV3->m_last_rx > 0)
      {
      writer->printf("       Last RX: %llds ago\n",
                     (long long)(monotonictime - MyOvmsServerV3->m_last_rx));
      }
    }
  }

void ovmsv3_update(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  if (MyOvmsServerV3 == NULL)
    {
    writer->puts("ERROR: OVMS v3 server has not been started");
    }
  else
    {
    const char* cname = cmd->GetName();
    const char* requested = "modified";

    if (strcmp(cname, "all") == 0)
      {
      requested = "all";
      }
    else if (strcmp(cname, "priority") == 0)
      {
      requested = "priority";
      }

    MyOvmsServerV3->RequestUpdate(requested);
    writer->printf("Server V3 data update for %s metrics has been scheduled\n", requested);
    }
  }

// Process metric request (payload: include patterns; use IdFilter)
void OvmsServerV3::ProcessClientMetricRequest(const std::string& clientid, const std::string& payload)
{
  if (payload.empty()) return;

  // Build a temporary include-only filter from the payload (supports *, prefix*)
  IdFilter reqfilter(TAG);
  reqfilter.LoadFilters(payload); // include only

  for (OvmsMetric* m = MyMetrics.m_first; m; m = m->m_next)
  {
  const std::string name(m->m_name);
  if (!reqfilter.CheckFilter(name))
    continue;
  if (m->IsDefined())
    TransmitMetric(m);
  }
}

// Process config request (payload: param/instance)
void OvmsServerV3::ProcessClientConfigRequest(const std::string& clientid, const std::string& payload)
  {
  if (payload.empty()) return;
  std::string req = payload;
  auto trim=[&](std::string& s){
    size_t a=s.find_first_not_of(" \t\r\n");
    size_t b=s.find_last_not_of(" \t\r\n");
    if (a==std::string::npos){ s.clear(); return; }
    s=s.substr(a,b-a+1);
  };
  trim(req);
  size_t sep=req.find('/');
  if (sep==std::string::npos) return;
  std::string param=req.substr(0,sep);
  std::string inst =req.substr(sep+1);
  if (param.empty()||inst.empty()) return;

  std::string value = MyConfig.GetParamValue(param.c_str(), inst.c_str());

  auto mglock = MongooseLock();
  if (!m_mgconn) return;

  std::string topic(m_topic_prefix);
  topic.append("client/").append(clientid).append("/config/");
  topic.append(mqtt_topic(param)).append("/").append(mqtt_topic(inst));

  mg_mqtt_publish(m_mgconn, topic.c_str(), NextMsgId(),
                  MG_MQTT_QOS(0), value.c_str(), value.length());
  ESP_LOGD(TAG,"Tx config %s=%s", topic.c_str(), value.c_str());
  }

OvmsServerV3Init MyOvmsServerV3Init  __attribute__ ((init_priority (6200)));

OvmsServerV3Init::OvmsServerV3Init()
  {
  ESP_LOGI(TAG, "Initialising OVMS V3 Server (6200)");

  OvmsCommand* cmd_server = MyCommandApp.FindCommand("server");
  OvmsCommand* cmd_v3 = cmd_server->RegisterCommand("v3","OVMS Server V3 Protocol", ovmsv3_status, "", 0, 0, false);
  cmd_v3->RegisterCommand("start","Start an OVMS V3 Server Connection",ovmsv3_start);
  cmd_v3->RegisterCommand("stop","Stop an OVMS V3 Server Connection",ovmsv3_stop);
  cmd_v3->RegisterCommand("status","Show OVMS V3 Server connection status",ovmsv3_status);

  OvmsCommand* cmd_update = cmd_v3->RegisterCommand("update", "Request OVMS V3 Server data update", ovmsv3_update);
  cmd_update->RegisterCommand("all", "Transmit all metrics", ovmsv3_update);
  cmd_update->RegisterCommand("modified", "Transmit modified metrics only", ovmsv3_update);
  cmd_update->RegisterCommand("priority", "Transmit priority metrics only", ovmsv3_update);

  using std::placeholders::_1;
  using std::placeholders::_2;
  MyEvents.RegisterEvent(TAG, "*", std::bind(&OvmsServerV3Init::EventListenerInit, this, _1, _2));

  MyConfig.RegisterParam("server.v3", "V3 Server Configuration", true, true);
  // Our instances:
  //   'server': The server name/ip
  //   'user': The server username
  //   'port': The port to connect to (default: 1883)
  // Also note:
  //  Parameter "vehicle", instance "id", is the vehicle ID
  //  Parameter "password", instance "server.v3", is the server password
  }

void OvmsServerV3Init::AutoInit()
  {
  if (MyConfig.GetParamValueBool("auto", "server.v3", false))
    MyOvmsServerV3 = new OvmsServerV3("oscv3");
  }
  
void OvmsServerV3Init::EventListenerInit(std::string event, void* data)
  {
  if (event.compare(0,7,"ticker.") == 0) return; // Skip ticker.* events
  if (event.compare(0,6,"clock.") == 0) return; // Skip clock.* events
  if (event.compare("system.event") == 0) return; // Skip event
  if (event.compare("system.wifi.scan.done") == 0) return; // Skip event

  if (MyOvmsServerV3)
    {
    MyOvmsServerV3->IncomingEvent(event, data);
    }
  }
  
