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

#ifndef __EVENT_H__
#define __EVENT_H__

#include <atomic>
#include <string>
#include <functional>
#include <map>
#include <list>
#include "esp_idf_version.h"
#if ESP_IDF_VERSION_MAJOR >= 4
#include <esp_event.h>
#else
#include <esp_event_loop.h>
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/timers.h"
#include "ovms_command.h"
#include "ovms_mutex.h"
#include "ovms_semaphore.h"

typedef std::function<void(std::string,void*)> EventCallback;

class EventCallbackEntry
  {
  public:
    EventCallbackEntry(std::string caller, EventCallback callback);
    virtual ~EventCallbackEntry();

  public:
    std::string m_caller;
    EventCallback m_callback;
    std::atomic<bool> m_deregistered;     // true = don't call anymore, about to be deleted
  };

typedef std::list<EventCallbackEntry*> EventCallbackList;

class EventMap : public  std::map<std::string, EventCallbackList*>
  {
  public:
    bool GetCompletion(OvmsWriter* writer, const char* token) const;
  };

typedef void (*event_signal_done_fn)(const char* event, void* data);

typedef enum
  {
  EVPH_PreCallbackLoop,       // Before execution of all registered listener callbacks
  EVPH_PostCallbackLoop,      // After execution of all registered listener callbacks, before script execution
  EVPH_FreeData,              // Cleanup (Att: not necessarily called in the OVMS Events context!)
  } event_phase_t;
typedef void (*event_signal_phase_fn)(const char* event, void* data, event_phase_t phase, void** phasedata);

extern void EventStdFree(const char* event, void* data);

typedef enum
  {
  EVENT_none = 0,             // Do nothing
  EVENT_addhandler,           // Add an event handler
  EVENT_removehandlers,       // Remove event handlers
  EVENT_signal,               // Raise a signal, optionally with a "done" callback and/or semaphore
  EVENT_phasedsignal,         // Raise a signal with an associated phase callback
  } event_msg_t;

typedef struct
  {
  union
    {
    struct
      {
      char* event;
      EventCallbackEntry* handler;
      } addhandler;
    struct
      {
      char* caller;
      } removehandlers;
    struct
      {
      char* event;
      void* data;
      event_signal_done_fn donefn;
      OvmsSemaphore* donesemaphore;
      } signal;
    struct
      {
      char* event;
      void* data;
      event_signal_phase_fn phasefn;
      void* phasedata;
      } phasedsignal;
    } body;
  event_msg_t type;
  } event_queue_t;

typedef std::list<TimerHandle_t> TimerList;
typedef std::map<TimerHandle_t, bool> TimerStatusMap;

class OvmsEvents
  {
  public:
    OvmsEvents();
    ~OvmsEvents();

  public:
    void RegisterEvent(std::string caller, std::string event, EventCallback callback);
    void DeregisterEvent(std::string caller);
    void SignalEvent(std::string event, void* data, event_signal_done_fn callback = NULL, uint32_t delay_ms = 0);
    void SignalEvent(std::string event, void* data, event_signal_phase_fn callback, void* phasedata = NULL, uint32_t delay_ms = 0);
    void SignalEvent(std::string event, void* data, OvmsSemaphore& semaphore, uint32_t delay_ms = 0);
    void SignalEvent(std::string event, void* data, size_t length, uint32_t delay_ms = 0);

  public:
    void EventTask();
    bool IsEventsTask();
    void FreeQueueSignalEvent(event_queue_t* msg);
#if ESP_IDF_VERSION_MAJOR >= 4
    static void ReceiveSystemEvent(void* handler_args, esp_event_base_t base, int32_t id, void* event_data);
#else
    static esp_err_t ReceiveSystemEvent(void *ctx, system_event_t *event);
    void SignalSystemEvent(system_event_t *event);
#endif
    const EventMap& Map() { return m_map; }

  protected:
    void HandleQueueSignalEvent(event_queue_t* msg);
    void HandleQueueAddHandler(event_queue_t* msg);
    void HandleQueueRemoveHandlers(event_queue_t* msg);

  protected:
    bool ScheduleEvent(event_queue_t* msg, uint32_t delay_ms);
    static void SignalScheduledEvent(TimerHandle_t timer);

  protected:
    EventMap m_map;                       // Note: only modified by the EventTask
    EventCallbackList m_pending;          // Handlers queued for being added to m_map
    OvmsRecMutex m_map_mutex;             // Protects m_map & m_pending, never held while running callbacks
    TimerList m_timers;
    TimerStatusMap m_timer_active;
    OvmsMutex m_timers_mutex;
#if ESP_IDF_VERSION_MAJOR >= 4
    esp_event_handler_instance_t event_handler_instance;
#endif

  public:
    bool m_trace;
    TaskHandle_t m_taskid;
    QueueHandle_t m_taskqueue;

  public:
    EventCallbackEntry* m_current_callback;
    std::string m_current_event;
    uint32_t m_current_started;
  };

extern OvmsEvents MyEvents;

#endif //#ifndef __EVENT_H__
