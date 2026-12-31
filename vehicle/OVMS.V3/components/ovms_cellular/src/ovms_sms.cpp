/*
;    Project:       Open Vehicle Monitor System
;    Date:          31st December 2026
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
static const char *TAG = "sms";

#include <cctype>
#include <inttypes.h>
#include "ovms_sms.h"
#include "ovms_cellular.h"
#include "ovms_config.h"
#include "ovms_notify.h"
#include "ovms_module.h"
#include "ovms_utils.h"
#include "buffered_shell.h"

OvmsSms MySms;

static void sms_cmd_status(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  bool sms_en = MyConfig.GetParamValueBool("modem", "enable.sms", false);
  bool cmd_en = MyConfig.GetParamValueBool("modem", "enable.sms.cmd", false);
  bool reply_en = MyConfig.GetParamValueBool("modem", "sms.cmd.reply", true);
  bool pin_set = MyConfig.IsDefined("password", "pin") && !MyConfig.GetParamValue("password", "pin").empty();
  std::vector<std::string> wl = MySms.GetWhitelist();

  writer->printf("SMS feature (modem enable.sms):     %s\n", sms_en ? "enabled" : "disabled");
  writer->printf("SMS command control (enable.sms.cmd): %s\n", cmd_en ? "enabled" : "disabled");
  writer->printf("SMS command reply (sms.cmd.reply):    %s\n", reply_en ? "enabled" : "disabled");
  writer->printf("PIN (password pin):                   %s\n", pin_set ? "configured" : "NOT SET");
  writer->printf("Sender whitelist (%u):\n", (unsigned)wl.size());
  if (wl.empty())
    {
    writer->puts("  (empty - all SMS commands rejected)");
    }
  else
    {
    for (size_t i = 0; i < wl.size(); ++i)
      {
      uint32_t rem = 0;
      if (MySms.IsLockedOut(wl[i], &rem))
        writer->printf("  - %s (locked for %" PRIu32 "s)\n", wl[i].c_str(), rem);
      else
        writer->printf("  - %s\n", wl[i].c_str());
      }
    }
  }

static void sms_cmd_enable(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  MyConfig.SetParamValueBool("modem", "enable.sms.cmd", true);
  writer->puts("SMS command control enabled.");
  if (!MyConfig.GetParamValueBool("modem", "enable.sms", false))
    writer->puts("Note: 'modem enable.sms' is disabled; enable it to receive/send SMS.");
  if (!MyConfig.IsDefined("password", "pin") || MyConfig.GetParamValue("password", "pin").empty())
    writer->puts("Warning: 'password pin' is not set; SMS commands will be rejected until a PIN is configured.");
  if (MySms.GetWhitelist().empty())
    writer->puts("Warning: 'modem sms.whitelist' is empty; add at least one authorized phone number.");
  }

static void sms_cmd_disable(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  MyConfig.SetParamValueBool("modem", "enable.sms.cmd", false);
  writer->puts("SMS command control disabled.");
  }

static void sms_cmd_whitelist_list(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  std::vector<std::string> wl = MySms.GetWhitelist();
  if (wl.empty())
    {
    writer->puts("SMS sender whitelist is empty.");
    return;
    }
  writer->printf("SMS sender whitelist (%u):\n", (unsigned)wl.size());
  for (size_t i = 0; i < wl.size(); ++i)
    writer->printf("  %s\n", wl[i].c_str());
  }

static void sms_cmd_whitelist_add(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  std::string norm = OvmsSms::NormalizePhoneNumber(argv[0]);
  if (norm.empty())
    {
    writer->puts("ERROR: Invalid phone number.");
    return;
    }
  if (MySms.AddWhitelist(norm))
    writer->printf("Added '%s' to SMS whitelist.\n", norm.c_str());
  else
    writer->printf("'%s' is already in SMS whitelist.\n", norm.c_str());
  }

static void sms_cmd_whitelist_remove(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  if (MySms.RemoveWhitelist(argv[0]))
    writer->printf("Removed '%s' from SMS whitelist.\n", argv[0]);
  else
    writer->printf("'%s' not found in SMS whitelist.\n", argv[0]);
  }

static void sms_cmd_whitelist_clear(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  MySms.ClearWhitelist();
  writer->puts("SMS sender whitelist cleared.");
  }

OvmsSms::OvmsSms()
  : m_worker(NULL)
  {
  }

OvmsSms::~OvmsSms()
  {
  }

void OvmsSms::Init(OvmsCommand* cmd_cellular)
  {
  if (!cmd_cellular)
    return;

  OvmsCommand* cmd_sms = cmd_cellular->RegisterCommand("sms", "SMS command control framework", sms_cmd_status, "", 0, 0, false);
  cmd_sms->RegisterCommand("status", "Show SMS command control status", sms_cmd_status, "", 0, 0, false);
  cmd_sms->RegisterCommand("enable", "Enable SMS shell command control", sms_cmd_enable);
  cmd_sms->RegisterCommand("disable", "Disable SMS shell command control", sms_cmd_disable);

  OvmsCommand* cmd_wl = cmd_sms->RegisterCommand("whitelist", "Manage SMS sender whitelist", sms_cmd_whitelist_list, "", 0, 0, false);
  cmd_wl->RegisterCommand("list", "List whitelisted phone numbers", sms_cmd_whitelist_list, "", 0, 0, false);
  cmd_wl->RegisterCommand("add", "Add phone number to whitelist", sms_cmd_whitelist_add, "<number>", 1, 1);
  cmd_wl->RegisterCommand("remove", "Remove phone number from whitelist", sms_cmd_whitelist_remove, "<number>", 1, 1);
  cmd_wl->RegisterCommand("clear", "Clear SMS sender whitelist", sms_cmd_whitelist_clear);
  }

std::string OvmsSms::TrimWhitespace(const std::string& text)
  {
  size_t first = text.find_first_not_of(" \t\r\n");
  if (first == std::string::npos)
    return "";
  size_t last = text.find_last_not_of(" \t\r\n");
  return text.substr(first, last - first + 1);
  }

std::string OvmsSms::NormalizePhoneNumber(const std::string& number)
  {
  std::string out;
  out.reserve(number.size());
  for (size_t i = 0; i < number.size(); ++i)
    {
    unsigned char ch = (unsigned char)number[i];
    if (std::isspace(ch) || ch == '-' || ch == '(' || ch == ')' || ch == '/' || ch == '.' || ch == '"')
      continue;
    out.push_back((char)ch);
    }
  if (out.compare(0, 2, "00") == 0 && out.size() > 2)
    {
    out.replace(0, 2, "+");
    }
  return out;
  }

std::vector<std::string> OvmsSms::GetWhitelist() const
  {
  std::vector<std::string> list;
  std::string raw = MyConfig.GetParamValue("modem", "sms.whitelist");
  size_t pos = 0;
  while (pos < raw.size())
    {
    size_t start = raw.find_first_not_of(",; \t\r\n", pos);
    if (start == std::string::npos)
      break;
    size_t end = raw.find_first_of(",; \t\r\n", start);
    std::string entry = (end == std::string::npos) ? raw.substr(start) : raw.substr(start, end - start);
    if (!entry.empty())
      list.push_back(entry);
    if (end == std::string::npos)
      break;
    pos = end + 1;
    }
  return list;
  }

bool OvmsSms::IsWhitelisted(const std::string& sender) const
  {
  std::string norm_sender = NormalizePhoneNumber(sender);
  if (norm_sender.empty())
    return false;

  std::vector<std::string> wl = GetWhitelist();
  for (size_t i = 0; i < wl.size(); ++i)
    {
    std::string norm_entry = NormalizePhoneNumber(wl[i]);
    if (!norm_entry.empty() && norm_entry == norm_sender)
      return true;
    }
  return false;
  }

bool OvmsSms::AddWhitelist(const std::string& number)
  {
  std::string norm = NormalizePhoneNumber(number);
  if (norm.empty())
    return false;

  std::vector<std::string> wl = GetWhitelist();
  for (size_t i = 0; i < wl.size(); ++i)
    {
    if (NormalizePhoneNumber(wl[i]) == norm)
      return false;
    }

  wl.push_back(norm);
  std::string joined;
  for (size_t i = 0; i < wl.size(); ++i)
    {
    if (i > 0) joined += ",";
    joined += wl[i];
    }
  MyConfig.SetParamValue("modem", "sms.whitelist", joined);
  return true;
  }

bool OvmsSms::RemoveWhitelist(const std::string& number)
  {
  std::string norm = NormalizePhoneNumber(number);
  if (norm.empty())
    return false;

  std::vector<std::string> wl = GetWhitelist();
  std::vector<std::string> updated;
  bool removed = false;
  for (size_t i = 0; i < wl.size(); ++i)
    {
    if (NormalizePhoneNumber(wl[i]) == norm)
      removed = true;
    else
      updated.push_back(wl[i]);
    }
  if (!removed)
    return false;

  if (updated.empty())
    {
    MyConfig.DeleteInstance("modem", "sms.whitelist");
    }
  else
    {
    std::string joined;
    for (size_t i = 0; i < updated.size(); ++i)
      {
      if (i > 0) joined += ",";
      joined += updated[i];
      }
    MyConfig.SetParamValue("modem", "sms.whitelist", joined);
    }
  return true;
  }

void OvmsSms::ClearWhitelist()
  {
  MyConfig.DeleteInstance("modem", "sms.whitelist");
  }

bool OvmsSms::IsLockedOut(const std::string& sender, uint32_t* remaining_sec)
  {
  std::string norm = NormalizePhoneNumber(sender);
  if (norm.empty())
    return false;

  OvmsMutexLock lock(&m_mutex);
  std::map<std::string, AuthState>::iterator it = m_auth_state.find(norm);
  if (it != m_auth_state.end() && it->second.locked_until > monotonictime)
    {
    if (remaining_sec)
      *remaining_sec = it->second.locked_until - monotonictime;
    return true;
    }
  return false;
  }

bool OvmsSms::ConstantTimeEquals(const std::string& a, const std::string& b)
  {
  if (a.size() != b.size())
    return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i)
    diff |= (unsigned char)(a[i] ^ b[i]);
  return diff == 0;
  }

std::string OvmsSms::FormatReplyText(const std::string& raw)
  {
  std::string clean = stripesc(raw.c_str());
  std::string out;
  out.reserve(clean.size());
  for (size_t i = 0; i < clean.size(); ++i)
    {
    unsigned char ch = (unsigned char)clean[i];
    if (ch == '\r')
      continue;
    if (ch == '\032' || ch == '\033')
      continue;
    if (ch == '\n' || ch == '\t' || (ch >= 0x20 && ch != 0x7F))
      out.push_back((char)ch);
    }
  out = TrimWhitespace(out);
  if (out.empty())
    return "OK";
  if (out.size() > SMS_CMD_MAX_REPLY_LEN)
    {
    out.resize(SMS_CMD_MAX_REPLY_LEN - 3);
    out += "...";
    }
  return out;
  }

bool OvmsSms::SendSms(const std::string& receiver, const std::string& text, std::string* response)
  {
  if (!MyConfig.GetParamValueBool("modem", "enable.sms"))
    {
    if (response) *response = "ERROR: SMS feature disabled!";
    return false;
    }

  PowerMode pm = MyModem ? MyModem->GetPowerMode() : Off;
  if (pm != On && pm != Devel)
    {
    if (response) *response = "ERROR: MODEM not powered on!";
    return false;
    }

  std::string clean_receiver;
  clean_receiver.reserve(receiver.size());
  for (size_t i = 0; i < receiver.size(); ++i)
    {
    char ch = receiver[i];
    if (ch != '"' && ch != '\r' && ch != '\n')
      clean_receiver.push_back(ch);
    }
  if (clean_receiver.empty())
    {
    if (response) *response = "ERROR: Invalid SMS receiver!";
    return false;
    }

  OvmsMutexLock lock(&MyModem->m_cmd_mutex, 3000);
  if (!lock.IsLocked())
    {
    if (response) *response = "ERROR: MODEM command channel in use, please retry";
    return false;
    }

  MyModem->m_cmd_output.clear();
  MyModem->m_cmd_running = true;

  std::string msg = "AT+CMGS=\"";
  msg.append(clean_receiver);
  msg.append("\"\r");

  if (!MyModem->txcmd(msg.c_str(), msg.length()))
    {
    MyModem->m_cmd_running = false;
    MyModem->m_cmd_output.clear();
    if (response) *response = "ERROR: MODEM command channel not available!";
    return false;
    }

  vTaskDelay(pdMS_TO_TICKS(20));

  std::string body;
  body.reserve(text.size() + 1);
  for (size_t i = 0; i < text.size(); ++i)
    {
    char ch = text[i];
    if (ch != '\032' && ch != '\033')
      body.push_back(ch);
    }
  body.push_back('\032');
  MyModem->txcmd(body.c_str(), body.length());

  bool done = MyModem->m_cmd_done.Take(pdMS_TO_TICKS(7000));
  MyModem->m_cmd_running = false;

  if (response)
    {
    size_t outpos = MyModem->m_cmd_output.find_first_not_of("> \r\n");
    if (outpos != std::string::npos)
      *response = MyModem->m_cmd_output.substr(outpos);
    else
      *response = MyModem->m_cmd_output;
    }

  MyModem->m_cmd_output.clear();
  return done;
  }

bool OvmsSms::QueueCommandJob(const std::string& sender, const std::string& command, const std::string& reply_override)
  {
  OvmsMutexLock lock(&m_mutex);
  if (m_jobs.size() >= SMS_CMD_MAX_QUEUE)
    {
    ESP_LOGW(TAG, "SMS command queue full, dropping request from %s", sender.c_str());
    return false;
    }

  SmsJob job;
  job.sender = sender;
  job.command = command;
  job.reply_override = reply_override;
  m_jobs.push_back(job);

  if (m_worker == NULL)
    {
    BaseType_t res = xTaskCreatePinnedToCore(
      WorkerTask, "OVMS SMS Cmd",
      CONFIG_OVMS_SYS_COMMAND_STACK_SIZE, this,
      CONFIG_OVMS_SYS_COMMAND_PRIORITY, &m_worker, CORE(1));
    if (res != pdPASS)
      {
      ESP_LOGE(TAG, "Failed to create SMS command worker task");
      m_worker = NULL;
      m_jobs.pop_back();
      return false;
      }
    AddTaskToMap(m_worker);
    }
  return true;
  }

void OvmsSms::WorkerTask(void* pvParameters)
  {
  OvmsSms* me = (OvmsSms*)pvParameters;
  me->ProcessJobs();
  vTaskDelete(NULL);
  }

void OvmsSms::ProcessJobs()
  {
  while (true)
    {
    SmsJob job;
      {
      OvmsMutexLock lock(&m_mutex);
      if (m_jobs.empty())
        {
        m_worker = NULL;
        break;
        }
      job = m_jobs.front();
      m_jobs.pop_front();
      }

    std::string reply_text;
    if (!job.reply_override.empty())
      {
      reply_text = job.reply_override;
      }
    else if (!job.command.empty())
      {
      ESP_LOGI(TAG, "Executing SMS command from %s: %s", job.sender.c_str(), job.command.c_str());
      std::string output = BufferedShell::ExecuteCommand(job.command, true);
      reply_text = FormatReplyText(output);
      ESP_LOGI(TAG, "SMS command completed (%d bytes output)", (int)output.size());
      }

    if (!reply_text.empty() && MyConfig.GetParamValueBool("modem", "sms.cmd.reply", true))
      {
      std::string resp;
      if (!SendSms(job.sender, reply_text, &resp))
        ESP_LOGW(TAG, "Failed to send SMS reply to %s: %s", job.sender.c_str(), resp.c_str());
      }
    }
  }

bool OvmsSms::HandleIncomingSms(const std::string& sender, const std::string& timestamp, const std::string& text)
  {
  if (!MyConfig.GetParamValueBool("modem", "enable.sms.cmd", false))
    return false;

  if (!IsWhitelisted(sender))
    {
    ESP_LOGD(TAG, "SMS from non-whitelisted sender %s ignored by command handler", sender.c_str());
    return false;
    }

  std::string norm_sender = NormalizePhoneNumber(sender);

  uint32_t rem = 0;
  if (IsLockedOut(sender, &rem))
    {
    ESP_LOGW(TAG, "SMS command from %s rejected: locked out (%" PRIu32 "s remaining)", sender.c_str(), rem);
    return true;
    }

  if (!MyConfig.IsDefined("password", "pin"))
    {
    ESP_LOGW(TAG, "SMS command from %s rejected: password pin not configured", sender.c_str());
    MyNotify.NotifyStringf("alert", "modem.sms.denied",
      "SMS command from %s rejected: password pin not configured", sender.c_str());
    return true;
    }

  std::string expected_pin = MyConfig.GetParamValue("password", "pin");
  if (expected_pin.empty())
    {
    ESP_LOGW(TAG, "SMS command from %s rejected: password pin is empty", sender.c_str());
    MyNotify.NotifyStringf("alert", "modem.sms.denied",
      "SMS command from %s rejected: password pin not configured", sender.c_str());
    return true;
    }

  std::string trimmed = TrimWhitespace(text);
  size_t sep = trimmed.find_first_of(" \t\r\n");
  std::string pin_token = (sep == std::string::npos) ? trimmed : trimmed.substr(0, sep);
  std::string cmd_text = (sep == std::string::npos) ? "" : TrimWhitespace(trimmed.substr(sep + 1));

  bool pin_ok = ConstantTimeEquals(pin_token, expected_pin);
  if (!pin_ok && !pin_token.empty() && pin_token.back() == ':')
    {
    std::string without_colon = pin_token.substr(0, pin_token.size() - 1);
    pin_ok = ConstantTimeEquals(without_colon, expected_pin);
    }

  if (!pin_ok)
    {
    bool locked_now = false;
      {
      OvmsMutexLock lock(&m_mutex);
      AuthState& st = m_auth_state[norm_sender];
      st.fail_count++;
      if (st.fail_count >= SMS_CMD_MAX_PIN_FAILS)
        {
        st.fail_count = 0;
        st.locked_until = monotonictime + SMS_CMD_LOCKOUT_SECONDS;
        locked_now = true;
        }
      }

    if (locked_now)
      {
      ESP_LOGE(TAG, "SMS commands from %s locked for %ds after %d failed PIN attempts",
        sender.c_str(), SMS_CMD_LOCKOUT_SECONDS, SMS_CMD_MAX_PIN_FAILS);
      MyNotify.NotifyStringf("alert", "modem.sms.locked",
        "SMS commands from %s locked for %ds due to invalid PIN", sender.c_str(), SMS_CMD_LOCKOUT_SECONDS);
      if (MyConfig.GetParamValueBool("modem", "sms.cmd.reply", true))
        QueueCommandJob(sender, "", "ERROR: Too many invalid PIN attempts. Locked for 5 min.");
      }
    else
      {
      ESP_LOGW(TAG, "SMS command from %s rejected: invalid PIN", sender.c_str());
      MyNotify.NotifyStringf("alert", "modem.sms.authfail",
        "SMS command from %s rejected: invalid PIN", sender.c_str());
      if (MyConfig.GetParamValueBool("modem", "sms.cmd.reply", true))
        QueueCommandJob(sender, "", "ERROR: Invalid PIN (format: <PIN> <command>)");
      }
    return true;
    }

    {
    OvmsMutexLock lock(&m_mutex);
    m_auth_state.erase(norm_sender);
    }

  if (cmd_text.empty())
    {
    ESP_LOGW(TAG, "SMS command from %s rejected: missing shell command", sender.c_str());
    if (MyConfig.GetParamValueBool("modem", "sms.cmd.reply", true))
      QueueCommandJob(sender, "", "ERROR: Missing command (format: <PIN> <command>)");
    return true;
    }

  ESP_LOGI(TAG, "SMS command accepted from %s (%s): %s", sender.c_str(), timestamp.c_str(), cmd_text.c_str());
  MyNotify.NotifyStringf("info", "modem.sms.cmd", "SMS command from %s: %s", sender.c_str(), cmd_text.c_str());
  QueueCommandJob(sender, cmd_text);
  return true;
  }
