// The BMS's side of a read of all cells and modules: answers the queued one-off requests.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct BmsSim {
    float volt[88];
    float temp[27];
    std::string no_reply;          // name of a request that gets no reply ("!v.xvg.cells.03")
    std::vector<std::string> asked;  // "1e40 1e41 ..." per request answered

    BmsSim() {
        for (float& v : volt) v = 3.866f;
        volt[8] = 3.863f;    // cell 9
        volt[76] = 3.870f;   // cell 77
        for (float& t : temp) t = 12.0f;
        temp[2] = 13.5f;     // module 3
        temp[22] = 10.5f;    // module 23
    }
    // Reply data after the first DID.
    std::string reply(uint16_t pid, const std::string& more) {
        std::vector<uint16_t> dids{pid};
        for (size_t i = 0; i + 1 < more.size(); i += 2)
            dids.push_back((uint16_t)(((uint8_t)more[i] << 8) | (uint8_t)more[i + 1]));
        std::string out, names;
        for (size_t i = 0; i < dids.size(); i++) {
            const uint16_t d = dids[i];
            char name[8];
            snprintf(name, sizeof(name), "%s%04x", i ? " " : "", d);
            names += name;
            if (i > 0) {
                out.push_back((char)(d >> 8));
                out.push_back((char)(d & 0xFF));
            }
            if (d >= 0x1E40 && d <= 0x1E97) {
                const int raw = (int)(volt[d - 0x1E40] * 1000 + 0.5f) - 1000;
                out.push_back((char)(raw >> 8));
                out.push_back((char)(raw & 0xFF));
            } else {
                const int n = d >= 0x7425 ? d - 0x7425 + 16 : d - 0x1EAE;
                out.push_back((char)(int)((temp[n] + 40) * 2 + 0.5f));
            }
        }
        asked.push_back(names);
        return out;
    }
    // Answers what is queued, except no_reply.
    int answer(OvmsVehicle* base) {
        int n = 0;
        auto queued = base->m_test_poll_requests;
        for (auto& q : queued) {
            if (q.first.rfind("!v.xvg.cells.", 0) != 0 || q.first == no_reply) continue;
            base->m_test_poll_requests.erase(q.first);
            auto once = std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(q.second);
            once->Succeed(reply(once->pid, once->request));
            n++;
        }
        return n;
    }
};
