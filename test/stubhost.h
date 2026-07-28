#pragma once

#include <utility>
#include <vector>

#include "../source/host.h"

class StubHost : public Host {
    public:
    StubHost();
    void stubInput(uint8_t kdown, uint8_t kheld);
    void stubInputP2(uint8_t kdown, uint8_t kheld);
    //queue per-scan states: each scanInput() pops one entry (kdown, kheld)
    //until the queue drains, then the sticky stubInput values apply again.
    //lets a test model edge-triggered hosts, where a press shows up in
    //exactly one scan and is gone by the next.
    void stubInputScanQueue(const std::vector<std::pair<uint8_t, uint8_t>>& states);
    //model a platform with nowhere to write cartdata (N64 without save media):
    //saves are dropped and reads come back empty. reset by the constructor.
    void stubReadOnlyCartData(bool readOnly);
};