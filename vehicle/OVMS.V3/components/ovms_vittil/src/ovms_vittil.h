/*
;    Project:       Open Vehicle Monitor System
;
;    Vittil crash reports: the glue between OVMS and the Vittil SDK
;    (components/vittil). The SDK is started once the system is up and the
;    module has a project key (ovms_vittil.cpp).
;
;    MIT licence, as the rest of OVMS.
*/

#ifndef __OVMS_VITTIL_H__
#define __OVMS_VITTIL_H__

#include <string>
#include "mongoose_client.h"

class OvmsVittil : public MongooseClient
  {
  public:
    OvmsVittil();

  public:
    void SystemStart(std::string event, void* data);
    void ConfigChanged(std::string event, void* data);
    void InterfaceChange(std::string event, void* data);

  private:
    void Start();
    void PingByLink();
    bool m_started;
  };

#endif //#ifndef __OVMS_VITTIL_H__
