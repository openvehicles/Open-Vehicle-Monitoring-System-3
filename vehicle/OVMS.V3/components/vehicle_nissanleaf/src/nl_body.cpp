/**
 * Project:      Open Vehicle Monitor System
 * Module:       Nissan Leaf body commands
 *
 * (c) 2026  Beat-YT
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "ovms_log.h"
static const char *TAG = "v-nissanleaf";

#include <string.h>
#include "ovms_command.h"
#include "ovms_config.h"
#include "metrics_standard.h"
#include "vehicle_nissanleaf.h"

////////////////////////////////////////////////////////////////////////
// Body commands, sent on the CAR bus. All gated on config xnl/control.enabled (default false).
//
// The BCM is the master of the body network: the network stays awake as long
// as it sees the BCM's system control frame 0x35d, so that frame wakes a
// sleeping car without waking the EV system. The charge port lid opens on the
// request bit the BCM sets in that frame for the key fob. Everything else
// uses the active tests of the BCM (service 0x30 in session 0xC0 on 0x745).

void OvmsVehicleNissanLeaf::BodyCommandAdd(uint8_t wait, uint16_t id, uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3, uint8_t b4, uint8_t b5)
  {
  body_step_t step = { wait, id, { b0, b1, b2, b3, b4, b5, 0, 0 } };
  m_body_steps.push_back(step);
  }

OvmsVehicle::vehicle_command_t OvmsVehicleNissanLeaf::BodyCommandStart(BodyCommand command)
  {
  if (cfg_ze1)
    {
    return NotImplemented;
    }
  if (!cfg_enable_write)
    {
    ESP_LOGE(TAG, "Body commands need config xnl/canwrite");
    return Fail;
    }
  if (!MyConfig.GetParamValueBool("xnl", "control.enabled", false))
    {
    ESP_LOGE(TAG, "Body commands need config xnl/control.enabled");
    return Fail;
    }
  // before 2013 the charge port lid has a manual release
  if (command == BODY_CHARGEPORT && MyConfig.GetParamValueInt("xnl", "modelyear", DEFAULT_MODEL_YEAR) < 2013)
    {
    return NotImplemented;
    }
  if (m_body_phase != BODY_PHASE_IDLE)
    {
    ESP_LOGW(TAG, "Body command refused: another one is running");
    return Fail;
    }
  if (m_ready)
    {
    ESP_LOGW(TAG, "Body command refused: car is ready to drive");
    return Fail;
    }
  if (command == BODY_LOCK && BodyDoorOpen())
    {
    ESP_LOGW(TAG, "Lock refused: a door is open");
    return Fail;
    }

  m_body_steps.clear();
  switch (command)
    {
    case BODY_CHARGEPORT:
      // the lid request of the BCM, three frames cover a lost one
      for (int i = 0; i < 3; i++)
        {
        BodyCommandAdd(1, 0x35d, 0x00, 0x03, 0x00, 0x00, 0x00, 0x08);
        }
      break;
    case BODY_LOCK:
    case BODY_UNLOCK:
      // active test 0x05 (door lock): 1 = lock all, 2 = unlock all
      BodyCommandAdd(1, 0x745, 0x02, 0x10, 0xc0, 0x00, 0x00, 0x00);
      BodyCommandAdd(3, 0x745, 0x04, 0x30, 0x05, 0x00, (command == BODY_LOCK) ? 0x01 : 0x02, 0x00);
      break;
    case BODY_HORN:
      // active test 0x22 (vehicle security horn): one 0.5s honk
      BodyCommandAdd(1, 0x745, 0x02, 0x10, 0xc0, 0x00, 0x00, 0x00);
      BodyCommandAdd(3, 0x745, 0x04, 0x30, 0x22, 0x00, 0x01, 0x00);
      break;
    case BODY_LIGHTS:
      // active test 0x3b (head lamp): low beams on for 1s
      BodyCommandAdd(1, 0x745, 0x02, 0x10, 0xc0, 0x00, 0x00, 0x00);
      BodyCommandAdd(3, 0x745, 0x04, 0x30, 0x3b, 0x20, 0x01, 0x00);
      BodyCommandAdd(10, 0x745, 0x04, 0x30, 0x3b, 0x20, 0x00, 0x00);
      break;
    case BODY_BUZZER:
      // active test 0x08 (key warning buzzer): on for 0.7s
      BodyCommandAdd(1, 0x745, 0x02, 0x10, 0xc0, 0x00, 0x00, 0x00);
      BodyCommandAdd(3, 0x745, 0x04, 0x30, 0x08, 0x20, 0x01, 0x00);
      BodyCommandAdd(7, 0x745, 0x04, 0x30, 0x08, 0x20, 0x00, 0x00);
      break;
    }

  m_body_command = command;
  m_body_pos = 0;
  m_lid_release_time = 0;
  // if the body network is asleep, wake it and keep it awake while the command runs
  m_body_heartbeat = (esp_log_timestamp() - m_can2_rx_time) > 1500;
  m_body_ticks = 20; // the BCM has 2s to show up
  m_body_phase = BODY_PHASE_WAIT_BCM;
  ESP_LOGI(TAG, "Body command %d started%s", command, m_body_heartbeat ? ", waking the body network" : "");
  xTimerStart(m_bodyCommandTimer, 0);
  return Success;
  }

bool OvmsVehicleNissanLeaf::BodyDoorOpen()
  {
  return StandardMetrics.ms_v_door_fl->AsBool() || StandardMetrics.ms_v_door_fr->AsBool() ||
         StandardMetrics.ms_v_door_rl->AsBool() || StandardMetrics.ms_v_door_rr->AsBool() ||
         StandardMetrics.ms_v_door_trunk->AsBool();
  }

// The BCM sends 0x60d every 100ms, three periods without one and it is not up
bool OvmsVehicleNissanLeaf::BodyBcmLive()
  {
  return esp_log_timestamp() - m_bcm_state_time < 300;
  }

// alert: text for the notification raised by Ticker1, the command has already returned to its caller
void OvmsVehicleNissanLeaf::BodyCommandStop(const char* result, const char* alert /*=NULL*/)
  {
  xTimerStop(m_bodyCommandTimer, 0);
  m_body_phase = BODY_PHASE_IDLE;
  m_body_heartbeat = false;
  ESP_LOGI(TAG, "Body command %d: %s", m_body_command, result);
  if (alert) m_body_alert = alert;
  }

// Keeps the body network awake while a command runs on a car that was asleep
void OvmsVehicleNissanLeaf::BodyHeartbeat()
  {
  // Once the BCM sends its own system control frame, copy it so that its
  // relay requests in byte 0 are kept. Byte 1 = 3 keeps the network awake.
  uint8_t data[8] = {0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  if (esp_log_timestamp() - m_bcm_control_time < 300)
    {
    memcpy(data, m_bcm_control, 8);
    data[1] = 0x03;
    }
  m_can2->WriteStandard(0x35d, 8, data);
  }

// Sends the next frame of the running command and sets the ticks to wait before the one after it.
// After the last frame the command moves on to BODY_PHASE_WAIT_RESULT.
void OvmsVehicleNissanLeaf::BodySendStep()
  {
  body_step_t& step = m_body_steps[m_body_pos++];
  m_can2->WriteStandard(step.id, 8, step.data);
  if (m_body_pos < m_body_steps.size())
    {
    m_body_ticks = m_body_steps[m_body_pos].wait;
    }
  else
    {
    // all frames sent, give the car time to show the result
    m_body_phase = BODY_PHASE_WAIT_RESULT;
    m_body_ticks = (m_body_command == BODY_CHARGEPORT) ? 15 :
                   (m_body_command == BODY_LOCK || m_body_command == BODY_UNLOCK) ? 20 : 7;
    }
  }

// Ends the command once the car shows the result, or when the ticks set by BodySendStep run out
void OvmsVehicleNissanLeaf::BodyCheckResult()
  {
  switch (m_body_command)
    {
    case BODY_CHARGEPORT:
      // set by a 0x50a with byte 5 = 1 received after the command started
      if (m_lid_release_time != 0) { BodyCommandStop("charge port released"); return; }
      if (m_body_ticks == 0) { BodyCommandStop("no release from the VCM"); return; }
      break;
    case BODY_LOCK:
      if (StandardMetrics.ms_v_env_locked->AsBool()) { BodyCommandStop("locked"); return; }
      if (m_body_ticks == 0) { BodyCommandStop("no lock from the BCM", "Lock failed: no lock from the BCM"); return; }
      break;
    case BODY_UNLOCK:
      if (!StandardMetrics.ms_v_env_locked->AsBool())
        {
        if (m_alarm_armed) BodyCommandStop("unlocked, alarm still armed", "Unlocked, the alarm is still armed");
        else BodyCommandStop("unlocked");
        return;
        }
      if (m_body_ticks == 0) { BodyCommandStop("no unlock from the BCM", "Unlock failed: no unlock from the BCM"); return; }
      break;
    default:
      // horn, lights and buzzer have no result to check
      if (m_body_ticks == 0) { BodyCommandStop("sent"); return; }
      break;
    }
  m_body_ticks--;
  }

// Called every 100ms while a body command runs: BodyCommandStart starts the timer
// in BODY_PHASE_WAIT_BCM, BodyCommandStop stops it.
void OvmsVehicleNissanLeaf::BodyCommandTimer()
  {
  // in every phase, if the body network was asleep when the command started
  if (m_body_heartbeat) BodyHeartbeat();

  switch (m_body_phase)
    {
    case BODY_PHASE_IDLE:
      break;

    // Wait for a 0x60d from the BCM, for the ticks set by BodyCommandStart.
    // The VCM answers before the BCM is up. The 0x60d brings fresh door states too.
    case BODY_PHASE_WAIT_BCM:
      if (!BodyBcmLive())
        {
        if (m_body_ticks == 0)
          {
          BodyCommandStop("no answer from the BCM",
            (m_body_command == BODY_LOCK) ? "Lock failed: no answer from the BCM" :
            (m_body_command == BODY_UNLOCK) ? "Unlock failed: no answer from the BCM" : NULL);
          }
        else m_body_ticks--;
        }
      else if (m_body_command == BODY_LOCK && BodyDoorOpen())
        {
        BodyCommandStop("refused, a door is open", "Lock failed: a door is open");
        }
      else
        {
        // the BCM is up, the first frame goes out in this tick
        m_body_phase = BODY_PHASE_SEND;
        BodySendStep();
        }
      break;

    // Send the remaining frames, each one "wait" ticks after the one before it
    case BODY_PHASE_SEND:
      if (--m_body_ticks == 0) BodySendStep();
      break;

    // All frames are sent, look for the result
    case BODY_PHASE_WAIT_RESULT:
      BodyCheckResult();
      break;
    }
  }

void OvmsVehicleNissanLeaf::shell_body_command(int verbosity, OvmsWriter* writer, OvmsCommand* cmd, int argc, const char* const* argv)
  {
  OvmsVehicleNissanLeaf* nl = GetInstance(writer);
  if (!nl)
    return;

  const char* what = cmd->GetName();
  BodyCommand command = BODY_CHARGEPORT;
  if (strcmp(what, "horn") == 0) command = BODY_HORN;
  else if (strcmp(what, "flash") == 0) command = BODY_LIGHTS;
  else if (strcmp(what, "buzzer") == 0) command = BODY_BUZZER;

  switch (nl->BodyCommandStart(command))
    {
    case Success:
      writer->puts("Sent");
      break;
    case NotImplemented:
      writer->puts("Error: not available for this model");
      break;
    default:
      writer->puts("Error: refused - see log");
      break;
    }
  }
