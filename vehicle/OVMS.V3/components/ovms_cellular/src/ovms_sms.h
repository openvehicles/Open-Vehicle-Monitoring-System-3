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

#ifndef __OVMS_SMS_H__
#define __OVMS_SMS_H__

#include <deque>
#include <map>
#include <string>
#include <vector>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ovms_command.h"
#include "ovms_mutex.h"

#define SMS_CMD_MAX_QUEUE       8
#define SMS_CMD_MAX_REPLY_LEN   160
#define SMS_CMD_MAX_PIN_FAILS   3
#define SMS_CMD_LOCKOUT_SECONDS 300

class OvmsSms
  {
  public:
    OvmsSms();
    ~OvmsSms();

  public:
    void Init(OvmsCommand* cmd_cellular);
    bool HandleIncomingSms(const std::string& sender, const std::string& timestamp, const std::string& text);
    bool SendSms(const std::string& receiver, const std::string& text, std::string* response = NULL);

  public:
    static std::string NormalizePhoneNumber(const std::string& number);
    std::vector<std::string> GetWhitelist() const;
    bool IsWhitelisted(const std::string& sender) const;
    bool AddWhitelist(const std::string& number);
    bool RemoveWhitelist(const std::string& number);
    void ClearWhitelist();
    bool IsLockedOut(const std::string& sender, uint32_t* remaining_sec = NULL);

  protected:
    struct SmsJob
      {
      std::string sender;
      std::string command;
      std::string reply_override;
      };

    struct AuthState
      {
      uint8_t fail_count;
      uint32_t locked_until;
      AuthState() : fail_count(0), locked_until(0) {}
      };

    bool QueueCommandJob(const std::string& sender, const std::string& command, const std::string& reply_override = "");
    static void WorkerTask(void* pvParameters);
    void ProcessJobs();

    static std::string TrimWhitespace(const std::string& text);
    static std::string FormatReplyText(const std::string& raw);
    static bool ConstantTimeEquals(const std::string& a, const std::string& b);

  protected:
    OvmsMutex m_mutex;
    std::deque<SmsJob> m_jobs;
    std::map<std::string, AuthState> m_auth_state;
    TaskHandle_t m_worker;
  };

extern OvmsSms MySms;

#endif // #ifndef __OVMS_SMS_H__
