// ng2 - Ninja Gaiden II static recompilation
//
// Centralized Title Update 3 (World disc, media ID 69F555CB) guest addresses
// and shared title-update constants.

#pragma once

#include <cstdint>

namespace ng2::addrs {

// Title Update 3's default.xexp for the World disc (the installers also check
// its SHA-1; the Japanese release's TU3 has the same size).
constexpr std::uintmax_t kTitleUpdate3Size = 2416640;

// Render manager and frame-synchronization state (used by high_fps).
namespace render {
constexpr uint32_t kQuitFlag = 0x83C07844;
constexpr uint32_t kGammaDirty = 0x83C07820;
constexpr uint32_t kVblankInterval = 0x84C5342C;
constexpr uint32_t kCutscene30fpsFlag = 0x84C555D8;
constexpr uint32_t kRenderCounter = 0x84C5572C;
constexpr uint32_t kPostPasses = 0x84C55758;
constexpr uint32_t kRenderEndFlagA = 0x84C55B48;
constexpr uint32_t kRenderEndFlagB = 0x84C55B4C;
constexpr uint32_t kSwapCounter = 0x84C55B54;
constexpr uint32_t kStagePoseParity = 0x851E2320;
constexpr uint32_t kRenderMgr = 0x859EEB64;
constexpr uint32_t kRenderMgrSlotParity = kRenderMgr + 1316;
constexpr uint32_t kSceneActive = kRenderMgr + 1324;  // 0x859EF090
constexpr uint32_t kTileResetFlag = 0x859F0518;
// The effects' views (a draw list each: a record buffer's cursor and count, then lists' ends and counts), four per
// frame in two buffers: the main loop fills one while the render thread draws the other (its index at +0x4AC).
constexpr uint32_t kEffectViews = 0x852B6080;
constexpr uint32_t kEffectViewsStride = 0x254;
constexpr uint32_t kEffectViewsSize = 4 * 0x8C;
constexpr uint32_t kEffectViewsDrawn = kEffectViews + 0x4AC;
}  // namespace render

// Options screen and menu state (sub_823E59A0, used by recomp_settings).
namespace options {
constexpr uint32_t kCursorSound = 0x8206EE68;  // the float the sounds take
constexpr uint32_t kListVtable = 0x822869B0;
constexpr uint32_t kListSize = 0x270;
constexpr uint32_t kPage = 0x83D017B0;
constexpr uint32_t kLastPage = 0x83D017B4;
constexpr uint32_t kDepth = 0x83D017B8;
constexpr uint32_t kCursors = 0x83D017CC;
constexpr uint32_t kPlayerPad = 0x84C3DA3E;
constexpr uint32_t kPadState = 0x84F5BBD8;
constexpr uint32_t kMenuModel = 0x8532EDB0;
constexpr uint32_t kPlayTimeText = 0x859F5574;  // UTF-16, from sub_836D0E90
}  // namespace options

}  // namespace ng2::addrs
