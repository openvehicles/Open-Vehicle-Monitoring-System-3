// The BMS's side of a read of all cells and modules, the capacity history and insulation / limits: answers the queued
// one-off requests.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Capacity history (74CC reply after the DID) like the one read from a car: 27 modules, room for 40 steps, 29 filled.
// Steps 0, 1, 3, 4 = 110.4 Ah and step 2 = 0 in every module; from step 5 the modules differ, falling from
// 108.6-109.2 Ah to the last step: 99.6 Ah, module 11 lowest (99.0 Ah), module 4 highest (100.8 Ah).
inline std::string BmsSimHistory() {
    std::string out = {27, 40, 0x04, 0x38};
    for (int m = 0; m < 27; m++) {
        for (int s = 0; s < 40; s++) {
            int raw = 0xFF;
            if (s < 5)
                raw = s == 2 ? 0x00 : 0xB8;
            else if (s < 28)
                raw = 181 - (s - 5) * 16 / 23 + m % 2;
            else if (s == 28)
                raw = m == 10 ? 165 : m == 3 ? 168 : 166;
            out.push_back((char)raw);
        }
    }
    return out;
}

// Insulation and current limits as read from a car while AC charging (reply after the first DID): system + 4740,
// battery + 10210, system - 4660, battery - 10210 kOhm; charge 111 A, discharge 373 A (predictive the same).
inline std::string BmsSimExtras() {
    const uint8_t b[] = {0x01, 0xda, 0x1e, 0x1e, 0x18, 0x03, 0xfd, 0x1b, 0x1e, 0x19, 0x01, 0xd2, 0x1e, 0x1e, 0x1a,
                         0x03, 0xfd, 0x2b, 0x1e, 0x1b, 0x00, 0x6f, 0x1e, 0x1c, 0x01, 0x75, 0x1e, 0x1d, 0x00, 0x6f,
                         0x1e, 0x1e, 0x01, 0x75};
    return std::string((const char*)b, sizeof(b));
}

struct BmsSim {
    float volt[88];
    float temp[27];
    std::string hist = BmsSimHistory();  // reply to the capacity history request
    int hist_answers = 0;
    std::string extras = BmsSimExtras();  // reply to the insulation / limits request
    int extras_answers = 0;
    std::string no_reply;  // name of a request that gets no reply ("!v.xvg.cells.03", "!v.xvg.hist", "!v.xvg.extras")
    std::vector<std::string> asked;  // "1e40 1e41 ..." per cells request answered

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
    // Answers what is queued (the cells only if `cells`), except no_reply.
    int answer(OvmsVehicle* base, bool cells = true) {
        int n = 0;
        auto queued = base->m_test_poll_requests;
        for (auto& q : queued) {
            const bool is_hist = q.first == "!v.xvg.hist";
            const bool is_extras = q.first == "!v.xvg.extras";
            const bool is_cells = q.first.rfind("!v.xvg.cells.", 0) == 0;
            if ((!is_hist && !is_extras && !(is_cells && cells)) || q.first == no_reply) continue;
            base->m_test_poll_requests.erase(q.first);
            auto once = std::dynamic_pointer_cast<OvmsPoller::OnceOffPoll>(q.second);
            if (is_hist) {
                hist_answers++;
                once->Succeed(hist);
            } else if (is_extras) {
                extras_answers++;
                once->Succeed(extras);
            } else {
                once->Succeed(reply(once->pid, once->request));
            }
            n++;
        }
        return n;
    }
};
