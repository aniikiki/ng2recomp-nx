#pragma once

#include <cstdint>

namespace ng2::nx {
void ObserveFrame(bool hud, bool menu, bool cutscene, uint16_t event, uint32_t pressed);
void ObservePresent(int64_t nowNs, bool success, bool keepAlive,
                    int64_t acquireNs, int64_t presentNs);
}
