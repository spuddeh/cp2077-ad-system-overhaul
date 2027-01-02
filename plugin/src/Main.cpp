// ======================================================================================
// Mod Name: Ad System Overhaul
// Author: Spuddeh
// Description: Draws world ads into larger render textures, and logs how the textures are
//              handed out.
// Mod Version: 1.3.0
// Credits: RED4ext by WopsS.
// ======================================================================================
//
// **World ads draw into textures from ink::WorldDynamicTextureManager.** The pool holds one
// texture per tier at 2048, two at 1024, four at 512, and so on down to 32. An ad wants the tier
// that matches its share of the screen; when that tier has no free texture it takes a smaller one,
// and with none at all its layer shows the ad group's fallback atlas.
//
// Three changes, each applied only when its bytes match:
//
// - **The wanted tier is worked out from the real screen size.** The game sets the tier bounds once
//   at 1920x1080 and never updates them, so at higher resolutions every ad drops a step. This build
//   computes the tier from the ad's pixel count on the current screen.
// - **The free list is sorted by tier before every pick.** The game's pick walks the free list and
//   stops at the first texture smaller than the wanted one, so it only finds the best texture when
//   the list runs largest to smallest. Releases leave it out of order, and an ad that took a small
//   texture from afar then fails every request for a larger one as V walks up to it.
// - **A refused visibility-box move is retried.** An ad spawns only while the renderer reports its
//   query box seen. The box is created at the ad's local bounds and moved into place once; during
//   heavy streaming the renderer refuses moves past 16384 a cycle, the game marks the box placed
//   anyway, and the ad keeps the district fallback image until its sector reloads. Clearing the
//   placed bit on a refusal makes the next visibility test push the box again.
// - **Texture priority.** An ad out of view keeps its texture until an ad in view is refused one; then the farthest
//   out-of-view ad holding a usable texture gives it up, the size wanted first. At the live cap the farthest
//   out-of-view ad gives up its slot.
// - **IgnoreOcclusion (off by default)** skips the renderer's answer and tests the ad's world box
//   against the frustum instead.
// - **No live cap on ads, street signs or message screens (the game's are 50, 40 and 20).** Each stays live until its sector unloads. When the
//   shared page or its records run low, the farthest out of view give their textures back.
// - **The pool's texture counts are planned per size** from the resolution setting (PlanPool), and the
//   shared page that holds every texture below 2048 is 4096 square or larger instead of 2048.
//
// It still counts, per wanted tier, which tier each ad got and how many fallbacks were shown, and
// logs a summary every 20 seconds while ads are being handed textures.
//
// **Addresses are game 2.5 RVAs, and each is checked against its first 16 bytes.** A different
// game build fails the check, nothing is hooked, and a log line says so.

#include "Build.hpp"
#include "PatternPaint.hpp"
#include <Windows.h>
#include <RED4ext/RED4ext.hpp>
#include "Menu.hpp"
#include "ReportNotes.hpp"
#include <RED4ext/TweakDB.hpp>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <intrin.h>
#include <algorithm>
#include <array>
#include <set>
#include <tuple>
#include <random>
#include <unordered_set>
#include <mutex>
#include <cfloat>
#include <vector>
#include <unordered_map>
#include <string>

namespace
{
// Written to the log's first line, so a tester's log names its build.
constexpr const char* kModVersion = "1.3.0";

// ink::WorldDynamicTextureManager
constexpr size_t kMgrTiers = 0x00;       // tier entries, 0x18 bytes each
constexpr size_t kMgrTierCount = 0x0C;
constexpr size_t kMgrTextures = 0x10;    // texture entries, 0x38 bytes each
constexpr size_t kMgrTextureCount = 0x1C;
constexpr size_t kMgrFree = 0x28;        // indices of free textures (uint32)
constexpr size_t kMgrFreeCount = 0x34;
constexpr size_t kMgrScreenW = 0x4C;     // float
constexpr size_t kMgrScreenH = 0x50;     // float

constexpr size_t kTierStride = 0x18;
constexpr size_t kTierCount = 0x00;      // uint32, textures in the tier
constexpr size_t kTierSize = 0x04;       // float, edge length
constexpr size_t kTierLower = 0x10;      // float, coverage an ad must exceed to want this tier

constexpr size_t kTexStride = 0x38;
constexpr size_t kTexTier = 0x30;        // uint32
constexpr size_t kTexObject = 0x10;      // DynamicTexture: its own for 2048 px, the shared page below
constexpr size_t kTexRect = 0x20;        // four floats, u0 v0 u1 v1 in the texture object

// ink::DTRequester
constexpr size_t kReqCoverage = 0x38;    // float, compared with the tier bounds
constexpr size_t kReqMaxBias = 0x3C;     // uint32
constexpr size_t kReqMinBias = 0x40;     // uint32

constexpr uint32_t kLowestTier = 6;      // the pick never goes below this
constexpr uint32_t kTopSize = 2048;      // tier 0 edge length; each tier halves it
constexpr int kTiers = 8;
constexpr ULONGLONG kSummaryMs = 20000;

struct Target
{
    const char* name;
    uintptr_t rva;
    uint8_t bytes[16];
};

// WorldDynamicTextureManager::Initialize()
constexpr Target kInitialize{"WorldDynamicTextureManager::Initialize", 0x5eafe0,
                             {0x48, 0x8b, 0xc4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41,
                              0x57, 0x48}};
// The pick: (manager, const WeakStorage<DTRequester>&, uint32 maxDrop) -> texture index or -1.
constexpr Target kPick{"WorldDynamicTextureManager texture pick", 0x6ff100,
                       {0x48, 0x8b, 0xc4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x68, 0x10, 0x48, 0x89, 0x70, 0x18,
                        0x48}};
// WorldDynamicTextureManager::AcquireTexture(const SharedStorage<DTRequester>&) -> bool
constexpr Target kAcquire{"WorldDynamicTextureManager::AcquireTexture", 0x6fe754,
                          {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7c, 0x24,
                           0x20, 0x55}};
// AdvertisementsLayer::SetFallbackTextureForComponent(const SharedStorage<IAdvertisementWidgetComponentWrapper>&)
constexpr Target kFallback{"AdvertisementsLayer::SetFallbackTextureForComponent", 0x81478c,
                           {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x55, 0x57, 0x41, 0x56,
                            0x48, 0x8b}};

// Whether a texture of a tier is free: (manager, tier) -> bool. The tick asks it before a pick whose held and wanted
// tiers differ, and skips the pick when it says no and the tiers are one apart. It tests texture indices 2^tier - 1 to
// 2^(tier + 1) - 2 on the free list, the game's own layout of 1, 2, 4 ... textures per tier. The plugin's pool has other
// counts, so those indices belong to other tiers: the detour reads each free texture's own tier instead.
constexpr Target kTierHasFree{"WorldDynamicTextureManager tier has a free texture", 0x6ff684,
                              {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x45, 0x32, 0xd2, 0x48, 0x8b, 0xd9, 0xe8, 0x37,
                               0x00, 0x00}};

// The wanted-tier function: (manager, const SharedStorage<DTRequester>&) -> tier.
// The job WorldFluffLayer::Draw schedules per popped instance (0x1406fe904) calls this, which lays out the widget and
// builds its draw commands (VirtualWindow::DrawWindow). Timed with Diagnostics on: the CPU cost of one redraw.
constexpr Target kDrawJob{"WorldFluffLayer instance draw job", 0x6fe978,
                          {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x70, 0x48, 0x8b, 0x41, 0x08, 0x33,
                           0xff}};
std::atomic<uint64_t> g_drawJobTicks{0}, g_drawJobMaxTicks{0};
std::atomic<uint32_t> g_drawJobs{0}, g_drawJobsOver1Ms{0};

// ink draws a widget with an effect (mask, wipe, glitch...) into a texture from one pool, ink::EffectRenderTextures, shared
// by every draw job. WidgetCompositor::DrawBatchPack (0x14028bd98) draws the widget without its effect when none is free.
// (pool, const Vector2& size, bool) -> texture index or -1.
constexpr Target kEffectAcquire{"EffectRenderTextures acquire", 0x28c364,
                                {0x48, 0x89, 0x5c, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57, 0x48, 0x83, 0xec,
                                 0x20, 0x48}};
// EffectRenderTextures::GetAvailableTexturesAmount_Lock(), asked once per widget with effects.
constexpr Target kEffectAvailable{"EffectRenderTextures available", 0x28d994,
                                  {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xd9, 0x48, 0x8d, 0x51, 0x48, 0x48,
                                   0x8d, 0x4c}};
// The pass that draws a widget through its effect. The pool's other caller only asks whether three textures fit, gives them
// back, and on a no draws what is waiting first: a refusal there loses nothing.
const build::Address kEffectDrawRva{0x28bad4, 0xaf81a0};
const build::Address kEffectDrawEndRva{0x28bce1, 0xaf846c};
constexpr size_t kEffectTextureCount = 0x0C; // uint32, textures in the pool
constexpr size_t kEffectFreeCount = 0x1C;    // uint32, free ones
std::atomic<uint32_t> g_effectAsked{0}, g_effectNoneFree{0}, g_effectTaken{0}, g_effectRefused{0};
std::atomic<uint32_t> g_effectRefusalsSeen{0}, g_effectLeastFree{UINT32_MAX}, g_effectPoolSize{0};
std::atomic<uint32_t> g_effectRoomRefused{0}; // refusals of the room check, not of a draw
std::atomic<uint32_t> g_effectRefusedHalf{0}; // refused ones that a half-size texture (2048x1024) would hold
std::atomic<uint32_t> g_effectSizes[4]{}; // longest side asked for: to 512, 1024, 2048, more

constexpr Target kWantedTier{"WorldDynamicTextureManager wanted tier", 0x6ff3e8,
                             {0x4c, 0x8b, 0x12, 0x33, 0xd2, 0x44, 0x8b, 0x49, 0x0c, 0xf3, 0x41, 0x0f, 0x10, 0x42,
                              0x38, 0x44}};

struct Patch;

// WorldDynamicTextureManager::Tick: the return address of its wanted-tier call (0x1406ff2fc), and its call of the
// requester's growth check (vfunc +0x28, NeedsRTEvaluation) when the held and wanted tiers are equal.
const build::Address kTickWantedReturnRva{0x6ff301, 0x0};
bool g_growthCheckPatched = false;
std::atomic<uint32_t> g_repicksSkipped[2]{};  // tick re-picks not asked for: out of view, in view

struct Patch
{
    const char* name;
    uintptr_t rva;
    uint8_t expected[10];
    uint8_t replacement[10];
    size_t length;
    uintptr_t rva251 = 0;        // 0: the same patch does not apply on 2.51
    uint8_t expected251[10] = {}; // all zero: as on 2.5
};

// The game makes two effect pools, each of 3 textures at screen size (rounded up to powers of two), 4 at half and 6 at a
// quarter of it, then 4 of each halving below that down to 32 px. Most ads use the quarter size and smaller; one that
// wipes or glitches its whole picture on a large board needs the half and full sizes.
// Quarter-size count: mov byte ptr [rsp+0x36], 6. Count of each smaller size: mov ebx, 4.
Patch g_effectPoolPatch{"effect textures", 0x185039f, {0xc6, 0x44, 0x24, 0x36, 0x06}, {0xc6, 0x44, 0x24, 0x36, 0x06}, 5, 0xa6086e};
Patch g_effectSmallPatch{"small effect textures", 0x5ea857, {0xbb, 0x04, 0x00, 0x00, 0x00}, {0xbb, 0x04, 0x00, 0x00, 0x00}, 5, 0xa606cb};
// Full-size and half-size counts, one write: mov word ptr [rsp+0x34], 0x0403.
Patch g_effectBigPatch{"big effect textures", 0x1850395, {0x66, 0xc7, 0x44, 0x24, 0x34, 0x03, 0x04}, {0x66, 0xc7, 0x44, 0x24, 0x34, 0x03, 0x04}, 7, 0xa60867};
uint32_t g_effectFull = 8, g_effectHalf = 8; // ini EffectTexturesFull, EffectTexturesHalf
uint32_t g_effectTextures = 24;     // ini EffectTextures: of each smaller size
constexpr uint32_t kEffectQuarter = 16; // of the quarter size, at most

// AdvertisementsLayer constructor: mov r9b, 50, the most live ad instances the layer holds
// (WorldFluffLayer +0x1B4, read by ProcessPendingComponents).
// The byte holds up to 255: the limit left if the cap check below cannot be patched.
Patch g_instanceCapPatch{"live ad cap", 0xf61635, {0x41, 0xb1, 0x32}, {0x41, 0xb1, 0xff}, 3, 0xd1cf99};
constexpr uint32_t kNoLiveAdLimit = 0x7FFFFFFF; // what the cap check compares against once patched
// ProcessPendingComponents reads the cap as a byte (movzx eax, byte ptr [rdi+0x1B4]); its only reader. Replaced with
// mov eax, kNoLiveAdLimit: live ads and street signs are bounded by world streaming and the texture pool, not by a count.
Patch g_capCheckPatch{"live ad cap check", 0x605d1e, {0x0f, 0xb6, 0x87, 0xb4, 0x01, 0x00, 0x00},
                      {0xb8, 0xff, 0xff, 0xff, 0x7f, 0x90, 0x90}, 7, 0xac190b, {0x0f, 0xb6, 0x83, 0xb4, 0x01, 0x00, 0x00}};
bool g_capCheckPatched = false;
// Every re-pick the growth check asks for has the held tier equal to the wanted one, which PickDetour refuses: the call
// is replaced with xor al, al so the tick skips the requester.
Patch g_growthCheckPatch{"texture tick growth check", 0x6ff309, {0x49, 0x8b, 0x16, 0x49, 0x8b, 0xce, 0xff, 0x52, 0x28},
                         {0x32, 0xc0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, 9};

// AdvertisementWidgetNodeInstanceWrapper::SetRenderTarget, the DynamicTexture* and ITexture*
// overloads. Both store the texture on the node instance (+0x130); the node's position is at +0x30.
constexpr Target kSetRtDynamic{"node ad SetRenderTarget(DynamicTexture*)", 0x31054c,
                               {0x48, 0x83, 0xec, 0x38, 0x48, 0x8b, 0x41, 0x18, 0x0f, 0x57, 0xc0, 0x4c, 0x8b, 0xca,
                                0x4c, 0x8b}};
constexpr Target kSetRtTexture{"node ad SetRenderTarget(ITexture*)", 0x812e60,
                               {0x48, 0x83, 0xec, 0x38, 0x48, 0x8b, 0x41, 0x18, 0x0f, 0x57, 0xc0, 0x4c, 0x8b, 0xca,
                                0x4c, 0x8b}};
constexpr size_t kWrapperNode = 0x10;      // node wrapper: the node instance
constexpr size_t kWrapperNodeRef = 0x18;   // node wrapper: its reference block
constexpr size_t kWrapperCoverage = 0x58;  // node wrapper: screen share, 0..1
constexpr size_t kNodePosition = 0x30;     // node instance: Vector4
// AdvertisementNodeInstance::ResolveVisibilityTest: 1 visible, 2 hidden (the renderer's occlusion
// answer for the ad's proxy), 0 no answer, which sends IsInCameraFrustum to its frustum-box test.
// Its only caller is the node wrapper's IsInCameraFrustum, and an ad that never counts as in view
// is never given a live instance: it keeps the district fallback image.
constexpr Target kVisibility{"AdvertisementNodeInstance::ResolveVisibilityTest", 0x605fc8,
                             {0x48, 0x8b, 0xc4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x70, 0x18, 0x48, 0x89, 0x78,
                              0x20, 0x55}};
bool g_ignoreOcclusion = true;
// AdvertisementWidgetNodeInstanceWrapper::IsInCameraFrustum(const CFrustum&) and
// AdvertisementNodeInstance::GetMeshBoundingBox(Box* out), for the watch log.
// StreetSignWidgetComponentWrapper::IsInCameraFrustum(CFrustum): a pending sign spawns only while this passes (cached
// at wrapper +0x5C). It runs the frustum test only when the sign component (wrapper +0x10, weak count at +0x18) has
// bit 2 set at +0x88, and answers no otherwise.
constexpr Target kSignInFrustum{"street sign IsInCameraFrustum", 0x60715c,
                                {0x40, 0x53, 0x48, 0x83, 0xec, 0x30, 0x48, 0x8b, 0x41, 0x18, 0x33, 0xdb, 0x0f, 0x57,
                                 0xc0, 0x4c}};
constexpr Target kInFrustum{"node ad IsInCameraFrustum", 0x605f38,
                            {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x50, 0x48, 0x8b, 0x41, 0x18,
                             0x0f, 0x57}};
const build::Address kGetMeshBoundingBoxRva{0x310080, 0x0};
// A node ad's mesh box in its own space, min and max, 8 floats. 2.51 has the function inlined, so its work is done here: the box of the
// mesh held at +0x98 (its count at +0xA0) times the node's scale at +0x50.
void NodeMeshBox(const void* aNode, float* aBox)
{
    const auto* node = static_cast<const uint8_t*>(aNode);
    if (kGetMeshBoundingBoxRva.Exists())
    {
        using BoxFn = void* (*)(const void*, float*);
        reinterpret_cast<BoxFn>(reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + kGetMeshBoundingBoxRva)(node, aBox);
        return;
    }
    std::memset(aBox, 0, 8 * sizeof(float));
    const auto* mesh = *reinterpret_cast<const uint8_t* const*>(node + 0x98);
    const auto* count = *reinterpret_cast<const uint32_t* const*>(node + 0xA0);
    if (!mesh || !count || *count == 0)
    {
        return;
    }
    const auto* scale = reinterpret_cast<const float*>(node + 0x50);
    const auto* box = reinterpret_cast<const float*>(mesh + 0x40);
    for (int i = 0; i < 8; ++i)
    {
        aBox[i] = box[i] * (i % 4 == 3 ? 1.0f : scale[i % 4]);
    }
}
constexpr size_t kNodeOrientation = 0x40;  // node instance: quaternion i, j, k, r
// CFrustum as IsInCameraFrustum's box test reads it: six planes (a, b, c, d) from +0x00, a point is
// inside a plane when a*x + b*y + c*z + d >= 0.
constexpr int kFrustumPlanes = 6;

// WorldFluffLayer::Draw redraws at most +0x1B3 instances a frame from a ring buffer of instances
// waiting to be redrawn (count +0x1EC); TryPopFromDrawingQueue takes one.
constexpr Target kLayerDraw{"WorldFluffLayer::Draw", 0x6fea1c,
                            {0x48, 0x8b, 0xc4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x70, 0x18, 0x48, 0x89, 0x78,
                             0x20, 0x48}};
constexpr Target kPopDraw{"WorldFluffLayer::TryPopFromDrawingQueue", 0x6ff904,
                          {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7c, 0x24, 0x20,
                           0x55}};
// WorldFluffLayer::AddInstanceToRedraw: queues a live instance for a redraw; GatherInstancesToDrawQueue is its only caller.
constexpr Target kAddRedraw{"WorldFluffLayer::AddInstanceToRedraw", 0x6fed80,
                            {0x48, 0x89, 0x5c, 0x24, 0x08, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41,
                             0x57}};
// The redraw queue: a ring of 16-byte instance handles, guarded by a byte spin lock (0 free, 0xFF held).
constexpr size_t kLayerQueueLock = 0x1B1;
constexpr size_t kLayerQueueData = 0x1E0;
constexpr size_t kLayerQueueCapacity = 0x1E8;
constexpr size_t kLayerQueueHead = 0x1F0;
constexpr size_t kQueueEntry = 0x10;
// Instance: set by AdvertisementInstance::Update on the update it comes into view, a new instance included.
constexpr size_t kInstanceCameIntoView = 0x9C;
constexpr size_t kLayerDrawQueueCount = 0x1EC;
// Instance: its node wrappers, 16-byte handles (the same fields as kInstanceWrappers further down).
constexpr size_t kInstanceWrappersEarly = 0x180;
constexpr size_t kInstanceWrapperCountEarly = 0x18C;
constexpr size_t kLayerDrawBudget = 0x1B3;
const build::Address kAdLayerVtableRva{0x314a760, 0x4540ee8};
// Ad node instance: its visibility query id, flags (bit 0: query box valid) and the mesh box the
// game last pushed to the query.
constexpr size_t kNodeQueryId = 0x1D0;
constexpr size_t kNodeQueryFlags = 0x1D5;
constexpr size_t kNodeQueryBox = 0x100;

// RenderVisibilityQueryOnlyBox::IsVisible(id) and ::ScheduleUpdate(id, const Box&). IsVisible answers
// false while the box's bit is set in the pending bitset (+0x10, one bit per id), else reads the
// culling pass's result bitset for the current frame.
constexpr Target kQobIsVisible{"RenderVisibilityQueryOnlyBox::IsVisible", 0x298c2c,
                               {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec,
                                0x20, 0x8b}};
constexpr Target kQobUpdate{"RenderVisibilityQueryOnlyBox::ScheduleUpdate", 0x298cf0,
                            {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18,
                             0x57}};
constexpr size_t kQobPendingBits = 0x10;
constexpr size_t kQobUpdatesThisFrame = 0x69880;
constexpr size_t kSceneUpdatesThisFrame251 = 0xE7B00; // the same count on 2.51, where the scene holds the query boxes
// The query-box frame cycle: CRenderCollector::DoCull_QueryOnlyBoxes starts the cull job (0x4f4f0c),
// which sets the box results and the flag (+0x1E98C4) that lets Swap flip the buffers and zero the
// update counter; ProcessPending places new and moved boxes.
constexpr Target kDoCullQob{"CRenderCollector::DoCull_QueryOnlyBoxes", 0xc47290,
                            {0x48, 0x83, 0xec, 0x58, 0x48, 0x8b, 0xc2, 0x0f, 0x29, 0x74, 0x24, 0x40, 0x4c, 0x8b, 0xc9,
                             0xba}};
constexpr Target kQobCullJob{"query-box cull job", 0x4f4f0c,
                             {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7c, 0x24,
                              0x18, 0x55}};
constexpr Target kQobSwap{"RenderVisibilityQueryOnlyBox::Swap", 0xc7c350,
                          {0x48, 0x89, 0x5c, 0x24, 0x18, 0x57, 0x48, 0x83, 0xec, 0x20, 0x33, 0xff, 0x48, 0x8b, 0xd9,
                           0x8d}};
constexpr Target kQobPending{"RenderVisibilityQueryOnlyBox::ProcessPending", 0x4f51b0,
                             {0x48, 0x89, 0x54, 0x24, 0x10, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41,
                              0x56, 0x41}};
constexpr size_t kQobResultsReady = 0x1E98C4;
// AdvertisementNodeInstance::UpdateVisibilityBox(const Box&): marks the node's query box valid
// (+0x1D5 bit 0) and asks the renderer to move it, without looking at the answer.
constexpr Target kUpdateVisBox{"AdvertisementNodeInstance::UpdateVisibilityBox", 0x118ff3c,
                               {0x48, 0x8b, 0xc4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x78, 0x18, 0x55, 0x48, 0x8d,
                                0x68, 0xa1}};
// IWorldWidgetComponent::UpdateVisibilityBox(const Box&): moves a component's query box (+0x2A0) for component ads,
// street signs and screens. Unlike the node ad version it reads the renderer's answer and clears the placed bit
// (+0x2A4 bit 3) on a refusal, so the next visibility test pushes again. Hooked with Diagnostics on, to count moves.
constexpr Target kComponentUpdateVisBox{"IWorldWidgetComponent::UpdateVisibilityBox", 0xbb11ec,
                                        {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x81, 0xec, 0x80, 0x00, 0x00, 0x00,
                                         0x4c, 0x8b, 0xc2}};
bool g_retryRefusedBoxes = true;

// WorldFluffLayer::Tick calls ReleaseOutOfFrustumInstances only while this global byte is set; it
// releases an instance once it has been out of view for 120 ticks.
const build::Address kReleaseOutOfViewFlagRva{0x51ce8d4, 0x4fc1e47};
// Called when an ad or street sign leaves the layer (streamed out, detached).
constexpr Target kUnregister{"WorldFluffLayer::UnregisterWorldFluffComponent", 0x8109d8,
                             {0x48, 0x89, 0x5c, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xfa, 0x48,
                              0x8b, 0xd9}};
// AdvertisementsLayer::CreateInstance (vtable +0x1D8): ProcessPendingComponents calls it for an in-view pending ad
// that passed the cap check; a null result puts the ad on the fallback and takes it off the waiting list.
constexpr Target kCreateInstance{"AdvertisementsLayer::CreateInstance", 0x811728,
                                 {0x40, 0x53, 0x48, 0x83, 0xec, 0x50, 0x49, 0x8b, 0x00, 0x48, 0x8b, 0xda, 0x48, 0x89,
                                  0x44, 0x24}};
// AdvertisementWidgetComponentWrapper::TrySetRandomContentFromTweak and IsInCameraFrustum: the ad component's own.
constexpr Target kSetComponentAd{"component ad TrySetRandomContentFromTweak", 0x1879d0,
                                 {0x40, 0x53, 0x48, 0x83, 0xec, 0x30, 0x48, 0x8b, 0x41, 0x18, 0x0f, 0x57, 0xc0, 0x4c,
                                  0x8b, 0xca}};
// WorldDynamicTextureManager::ReleaseTexture: returns a requester's texture to the pool. The per-instance update
// (0x140604f68) calls it the frame an instance leaves view; the other caller (0x1406fe381) is not that path.
constexpr Target kReleaseTexture{"WorldDynamicTextureManager::ReleaseTexture", 0x6fe58c,
                                 {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7c, 0x24,
                                  0x20, 0x55}};
const build::Address kOutOfViewReleaseReturnRva{0x6050cc, 0xd3bec4};
// WorldDynamicTextureManager::ReplaceTexture: gives the requester's current texture back to the free list and applies
// its replacement in the same call; OnTextureApply then binds the new texture to the meshes at once.
constexpr Target kReplaceTexture{"WorldDynamicTextureManager::ReplaceTexture", 0x6ffc90,
                                 {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x7c, 0x24, 0x18, 0x55, 0x48, 0x8b, 0xec,
                                  0x48, 0x83}};
// AdvertisementInstance / StreetSignInstance::RefreshComponentsRenderTarget: binds the instance's texture to every
// wrapper's mesh (wrapper vtable +0x30 SetRenderTarget, +0x38 SetRenderTargetUV).
constexpr Target kRefreshAdTargets{"AdvertisementInstance::RefreshComponentsRenderTarget", 0x310968,
                                   {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24,
                                    0x18, 0x57}};
constexpr Target kRefreshSignTargets{"StreetSignInstance::RefreshComponentsRenderTarget", 0x310acc,
                                     {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74,
                                      0x24, 0x18, 0x57}};
constexpr size_t kRequesterTexture = 0x10; // DTRequester: the DynamicTexture it holds
constexpr size_t kTexEntryTexture = 0x10;  // texture entry: its DynamicTexture
constexpr size_t kMgrLock = 0x54;          // manager byte spin lock (0 free, 0xFF held)
constexpr Target kSetAd{"node ad TrySetRandomContentFromTweak", 0x187ffc,
                        {0x40, 0x53, 0x48, 0x83, 0xec, 0x40, 0x48, 0x8b, 0x41, 0x18, 0x0f, 0x57, 0xc0, 0x48, 0x8b,
                         0xda}};
constexpr Target kReleaseOutOfView{"WorldFluffLayer::ReleaseOutOfFrustumInstances", 0x276b048,
                                   {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x6c, 0x24, 0x18, 0x48, 0x89, 0x74,
                                    0x24, 0x20, 0x57}};
// The game never runs this release (its flag is 0). The plugin turns it on for the ad layer every frame and decides
// what it releases: live slots for in-view ads waiting at the cap, and textures for in-view ads refused one. Street
// signs are never released by it: they leave when their sector unloads.

// StreetSignsLayer constructor: mov r9b, 40, the most live street sign instances. g_capCheckPatch is in code both layers
// share, so it lifts this cap too; 255 is the limit left if that check cannot be patched.
Patch g_signCapPatch{"live sign cap", 0xf615a5, {0x41, 0xb1, 0x28}, {0x41, 0xb1, 0xff}, 3, 0xbea817};
const build::Address kSignLayerVtableRva{0x314a548, 0x451d940};
constexpr Target kSignFallback{"StreetSignsLayer::SetFallbackTextureForComponent", 0x30ffc4,
                               {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec,
                                0x40, 0x48}};
float g_watch[3] = {0, 0, 0};
float g_watchRadius = 0;                   // 0 = no watch
constexpr size_t kLayerInstanceCount = 0x15C; // WorldFluffLayer: live instances
constexpr size_t kLayerInstancesEarly = 0x150; // WorldFluffLayer: live instance handles, 16 bytes each
// WorldFluffLayer::PredictFutureFrustum writes the view the camera is turning toward here each tick:
// the last rotation change times 8, clamped to 100 degrees.

// Initialize: mov dword [rbp+0xB8] / [rbp+0xBC], 2048.0f, the shared page's width and height.
Patch g_pageWPatch{"shared page width", 0x5eb02f,
                            {0xc7, 0x85, 0xb8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x45},
                            {0xc7, 0x85, 0xb8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x45}, 10, 0xd3d132, {0xc7, 0x44, 0x24, 0x68, 0x00, 0x00, 0x00, 0x45}};
Patch g_pageHPatch{"shared page height", 0x5eb039,
                            {0xc7, 0x85, 0xbc, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x45},
                            {0xc7, 0x85, 0xbc, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x45}, 10, 0xd3d13d, {0xc7, 0x44, 0x24, 0x6c, 0x00, 0x00, 0x00, 0x45}};

// WorldFluffLayer's per-frame update (0x140606220) walks the live instances from where the last frame stopped (layer
// +0x1B8), adding each one's board count (+0x18C), until the sum passes the byte at layer +0x1B5 (128; ads and street
// signs are the only fluff layers). An instance's update (0x140604f68) refreshes its boards' coverage and visibility
// (vfunc +0x48: coverage +0x38, in view +0x98), asks for a texture, and binds it (+0x50, RefreshComponentsRenderTarget).
// The patch loads UpdateBudget in place of that byte: mov r15d, imm32; nop; nop.
constexpr size_t kLayerUpdateBudget = 0x1B5;
constexpr size_t kInstanceUpdateWeight = 0x18C;
Patch g_updateBudgetPatch{"fluff layer update budget", 0x606287, {0x44, 0x0f, 0xb6, 0xb9, 0xb5, 0x01, 0x00, 0x00},
                          {0x41, 0xbf, 0x80, 0x00, 0x00, 0x00, 0x90, 0x90}, 8, 0xac1c0d, {0x44, 0x0f, 0xb6, 0xbf, 0xb5, 0x01, 0x00, 0x00}};
uint32_t g_updateBudget = 0; // ini UpdateBudget; 0 keeps the game's byte
// An animated ad in view pauses at its next marker below 8% coverage: comiss xmm6, [rip+disp32] at 0x14249e33e, in the
// instance's view check. That 8.0 is shared with PredictFutureFrustum, so the operand is pointed at a float of the
// plugin's own, in a page within 2 GB of the exe, which AnimateAbove sets live.
Patch g_animatePatch{"animated ad pause threshold", 0x249e33e, {0x0f, 0x2f, 0x35, 0x53, 0xbd, 0x31, 0x01},
                     {0x0f, 0x2f, 0x35, 0x00, 0x00, 0x00, 0x00}, 7, 0xd5b99a, {0x0f, 0x2f, 0x3d, 0x97, 0x3e, 0xca, 0x03}};
float* g_animateAbove = nullptr; // the plugin's float the patched comparison reads
float g_animateAboveSetting = 0.0f;

// A page within reach of a rip-relative operand in the exe.
void* AllocateNearExe()
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    for (uintptr_t at = (base - 0x10000) & ~static_cast<uintptr_t>(0xFFFF); at > base - 0x70000000; at -= 0x10000)
    {
        if (void* page = VirtualAlloc(reinterpret_cast<void*>(at), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
        {
            return page;
        }
    }
    return nullptr;
}

const RED4ext::v1::Sdk* g_sdk = nullptr;
RED4ext::v1::PluginHandle g_handle = nullptr;

void Log(const std::string& aText)
{
    if (g_sdk && g_sdk->logger)
    {
        g_sdk->logger->Info(g_handle, aText.c_str());
    }
}

template<typename T>
T Read(const void* aBase, size_t aOffset)
{
    T value;
    std::memcpy(&value, reinterpret_cast<const uint8_t*>(aBase) + aOffset, sizeof(T));
    return value;
}

std::string Fmt(const char* aFormat, ...)
{
    va_list args;
    va_start(args, aFormat);
    va_list copy;
    va_copy(copy, args);
    const int length = std::vsnprintf(nullptr, 0, aFormat, copy);
    va_end(copy);
    std::string text(length > 0 ? static_cast<size_t>(length) : 0, '\0');
    if (length > 0)
    {
        std::vsnprintf(text.data(), text.size() + 1, aFormat, args);
    }
    va_end(args);
    return text;
}

// Counters since the last summary, [path][wanted][got]; got == kTiers - 1 is "no texture".
// Path 0 is a first pick (AcquireTexture, any tier allowed); path 1 is an upgrade attempt by an ad
// that already holds a texture, allowed only tiers up to aMaxTier.
std::atomic<uint32_t> g_picks[2][kTiers][kTiers];
std::atomic<uint32_t> g_failLines{0};
std::atomic<uint32_t> g_acquireOk{0};
std::atomic<uint32_t> g_acquireFail{0};
std::atomic<uint32_t> g_fallbacks{0};
std::atomic<uint64_t> g_totalPicks{0};
std::atomic<uint64_t> g_totalDowngrades{0};
std::atomic<uint64_t> g_totalFails{0};
std::atomic<uint64_t> g_totalFallbacks{0};
std::atomic<uint32_t> g_scanMisses{0};       // since the last summary
std::atomic<uint64_t> g_totalScanMisses{0};
std::atomic<uint32_t> g_missLines{0};
std::atomic<uint32_t> g_hiddenAnswers{0};    // since the last summary
std::atomic<uint32_t> g_visibleAnswers{0};
std::atomic<uint32_t> g_releaseCalls{0};

// The plugin's own time per hook, read from the CPU timestamp counter: a nested timer pauses the one around it, and
// every call into the game's original goes through Orig, which pauses the running timer. Reported per query-box cull
// pass, about one a frame.
enum CostId : uint32_t { kCostInitialize, kCostWantedTier, kCostPick, kCostAcquire, kCostSetRtDynamic, kCostSetRtTexture, kCostQobIsVisible, kCostDoCull, kCostCullJob, kCostSwap, kCostPending, kCostUpdateVisBox, kCostQobUpdate, kCostVisibility, kCostInFrustum, kCostLayerDraw, kCostCreateInstance, kCostReplaceTexture, kCostRefreshAd, kCostRefreshSign, kCostReleaseTexture, kCostAddRedraw, kCostPopDraw, kCostSignFallback, kCostCanSpawn, kCostAdLayerDtor, kCostSignLayerDtor, kCostRelease, kCostSetAd, kCostSetComponentAd, kCostCreateQob, kCostUnregister, kCostFallback, kCostSummary, kCostQualitySample, kCostHolderText, kCostBindDrawn, kCostDropOutOfView, kCostServeDemand, kCostReleaseOnDemand, kCostTierHasFree, kCostAdPick, kCostCount };
constexpr const char* kCostNames[kCostCount] = {"Initialize", "WantedTier", "Pick", "Acquire", "SetRtDynamic", "SetRtTexture", "QobIsVisible", "DoCull", "CullJob", "Swap", "Pending", "UpdateVisBox", "QobUpdate", "Visibility", "InFrustum", "LayerDraw", "CreateInstance", "ReplaceTexture", "RefreshAd", "RefreshSign", "ReleaseTexture", "AddRedraw", "PopDraw", "SignFallback", "CanSpawn", "AdLayerDtor", "SignLayerDtor", "Release", "SetAd", "SetComponentAd", "CreateQob", "Unregister", "Fallback", "Summary", "QualitySample", "HolderText", "BindDrawn", "DropOutOfView", "ServeDemand", "ReleaseOnDemand", "TierHasFree", "AdPick"};
constexpr CostId kLegacyCosts[] = {kCostPick, kCostQobIsVisible, kCostUpdateVisBox, kCostQobUpdate, kCostVisibility, kCostInFrustum}; // the query and pick hooks: the "plugin hook time" line
std::atomic<uint64_t> g_costTsc[kCostCount]{};
std::atomic<uint64_t> g_costCalls[kCostCount]{};
std::atomic<uint32_t> g_costPasses{0};
// [Plugin] Diagnostics, read once at load. Off: no summaries, no timers, and the logging-only hooks are not installed.
bool g_diagnostics = false;
struct Cost;
thread_local Cost* t_cost = nullptr;
struct Cost
{
    CostId id;
    Cost* outer;
    uint64_t start = 0, paused = 0, pausedAt = 0;
    uint32_t pauses = 0; // a game original can call back into another hook while this timer is paused
    bool active;
    explicit Cost(CostId aId) : id(aId), outer(t_cost), active(g_diagnostics)
    {
        if (!active)
        {
            return;
        }
        if (outer)
        {
            outer->Pause();
        }
        t_cost = this;
        start = __rdtsc();
    }
    void Pause()
    {
        if (pauses++ == 0)
        {
            pausedAt = __rdtsc();
        }
    }
    void Resume()
    {
        if (--pauses == 0)
        {
            paused += __rdtsc() - pausedAt;
        }
    }
    ~Cost()
    {
        if (!active)
        {
            return;
        }
        g_costTsc[id] += __rdtsc() - start - paused;
        ++g_costCalls[id];
        t_cost = outer;
        if (outer)
        {
            outer->Resume();
        }
    }
};
// Calls a game function with the running timer paused, so the hook's figure is the plugin's own time.
template <class F, class... A>
decltype(auto) Orig(F aFn, A&&... aArgs)
{
    struct Pause
    {
        Cost* cost;
        Pause() : cost(t_cost) { if (cost) cost->Pause(); }
        ~Pause() { if (cost) cost->Resume(); }
    } pause;
    return aFn(std::forward<A>(aArgs)...);
}

// Per cull pass since the last summary: the total, the six query and pick hooks, and every hook over one microsecond
// with its calls a pass, largest first. Timestamp ticks are converted with the rate measured between two summaries.
std::string CostSummary()
{
    static uint64_t lastTsc = 0;
    static LARGE_INTEGER lastQpc{};
    LARGE_INTEGER qpc, freq;
    QueryPerformanceCounter(&qpc);
    QueryPerformanceFrequency(&freq);
    const uint64_t tsc = __rdtsc();
    const double seconds = lastTsc ? static_cast<double>(qpc.QuadPart - lastQpc.QuadPart) / freq.QuadPart : 0.0;
    const double tscPerUs = seconds > 0 ? static_cast<double>(tsc - lastTsc) / (seconds * 1e6) : 0.0;
    lastTsc = tsc;
    lastQpc = qpc;
    const uint32_t passes = g_costPasses.exchange(0);
    uint64_t ticks[kCostCount], calls[kCostCount];
    for (uint32_t i = 0; i < kCostCount; ++i)
    {
        ticks[i] = g_costTsc[i].exchange(0);
        calls[i] = g_costCalls[i].exchange(0);
    }
    if (tscPerUs <= 0 || passes == 0)
    {
        return "\n  plugin hook time: measured from the next summary on";
    }
    auto perPass = [&](uint64_t aTicks) { return static_cast<double>(aTicks) / tscPerUs / passes; };
    uint64_t total = 0, legacy = 0;
    for (uint32_t i = 0; i < kCostCount; ++i)
    {
        total += ticks[i];
    }
    for (CostId id : kLegacyCosts)
    {
        legacy += ticks[id];
    }
    std::vector<uint32_t> order;
    for (uint32_t i = 0; i < kCostCount; ++i)
    {
        if (perPass(ticks[i]) >= 1.0)
        {
            order.push_back(i);
        }
    }
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return ticks[a] > ticks[b]; });
    std::string by;
    for (uint32_t i : order)
    {
        by += Fmt("%s%s %.1f us (%.1f calls)", by.empty() ? "" : ", ", kCostNames[i], perPass(ticks[i]),
                  static_cast<double>(calls[i]) / passes);
    }
    return Fmt("\n  plugin hook time: %.1f us a cull pass (%u passes); all hooks %.1f us\n  hook time by hook (a cull pass): %s",
               perPass(legacy), passes, perPass(total), by.empty() ? "none over 1 us" : by.c_str());
}

extern std::atomic<uint32_t> g_frameBins[];
extern std::atomic<uint32_t> g_frameGaps;
extern std::atomic<uint64_t> g_frameGapMs;
// Milliseconds the game has spent drawing frames: a gap over kFrameGapMs (a menu, a loading screen) does not count. Every wait the
// log reports is timed with it. It moves once a frame, only with Diagnostics on, and starts at 1 because 0 means not set.
std::atomic<ULONGLONG> g_playMs{1};
ULONGLONG PlayMs()
{
    return g_playMs.load();
}
extern std::atomic<uint64_t> g_frameMaxUs;

// Frames since the last summary: average and median time, the slowest 1% and 0.1% (the time a frame in them
// reaches), frames over 33 and 50 ms, the longest, and gaps over a second left out of all of it.
std::string FrameSummary()
{
    constexpr uint32_t bins = 400;
    constexpr double binMs = 0.5;
    uint32_t n[bins];
    uint64_t frames = 0;
    double sumMs = 0;
    for (uint32_t i = 0; i < bins; ++i)
    {
        n[i] = g_frameBins[i].exchange(0);
        frames += n[i];
        sumMs += n[i] * (i + 0.5) * binMs;
    }
    const uint32_t gaps = g_frameGaps.exchange(0);
    const uint64_t gapMs = g_frameGapMs.exchange(0);
    const std::string paused = gapMs ? Fmt("\n  not playing for %.0f s of this summary (in a menu or loading), left out of every wait in it",
                                           static_cast<double>(gapMs) / 1000.0)
                                     : std::string{};
    const double maxMs = static_cast<double>(g_frameMaxUs.exchange(0)) / 1000.0;
    if (frames == 0)
    {
        return Fmt("\n  frame time: no frames (gaps over 1 s %u)", gaps) + paused;
    }
    // The bin where the slowest share of frames starts, read from the long end.
    auto slowest = [&](double aShare)
    {
        const auto want = (std::max)(static_cast<uint64_t>(frames * aShare), uint64_t{1});
        uint64_t seen = 0;
        for (uint32_t i = bins; i-- > 0;)
        {
            seen += n[i];
            if (seen >= want)
            {
                return i * binMs;
            }
        }
        return 0.0;
    };
    uint64_t over33 = 0, over50 = 0;
    for (uint32_t i = 0; i < bins; ++i)
    {
        over33 += i * binMs >= 33.0 ? n[i] : 0;
        over50 += i * binMs >= 50.0 ? n[i] : 0;
    }
    const double avg = sumMs / frames;
    return Fmt("\n  frame time: %llu frames, average %.1f ms (%.0f fps), median %.1f ms, slowest 1%% %.1f ms, slowest 0.1%% "
               "%.1f ms; over 33 ms %llu, over 50 ms %llu, longest %.1f ms; gaps over 1 s %u",
               frames, avg, 1000.0 / avg, slowest(0.5), slowest(0.01), slowest(0.001), over33, over50, maxMs, gaps) + paused;
}

// Camera position and distance scale, as the query-box cull job reads them (job +0x20, +0x30).
float g_camPos[3] = {};
std::atomic<float> g_cullScale{0};
// Camera distance of ads at the moment they go live, in metres.
constexpr float kDistanceEdges[] = {25, 50, 100, 150, 200, 300};
constexpr int kDistanceBuckets = 7;
std::atomic<uint32_t> g_liveDistance[kDistanceBuckets] = {};

std::wstring g_iniPath;
FILETIME g_iniWritten{};
ULONGLONG g_nextIniCheck = 0;
// The ad layer's live cap as ProcessPendingComponents applies it: none once patched, else the layer's byte.
uint32_t AdCap(const void* aLayer)
{
    return g_capCheckPatched ? kNoLiveAdLimit : *(static_cast<const uint8_t*>(aLayer) + 0x1B4);
}
// Pool shape. Textures per size an ad wanted when last in view at a 2560x1440 screen at the densest spot in the city
// (the world index audit's densest road node, Japantown), with room for street signs; index 1 is 1024 px, 6 is 32 px.
// The 2048 px size is kTopCount textures of their own; every smaller size is a rectangle in the shared page.
constexpr uint32_t kTopCount = 3;
// Textures per size (1024 to 32 px) for each page at 2560x1440, from the counts in use at the busiest places seen:
// Low 64 MB, Medium 128 MB, High 256 MB, Ultra 512 MB. Other screens shift every size up or down.
constexpr double kPlan1440[4][kLowestTier + 1] = {{0, 4, 12, 96, 128, 128, 128},
                                                   {0, 8, 40, 176, 128, 64, 64},
                                                   {0, 24, 72, 280, 160, 96, 96},
                                                   {0, 56, 144, 400, 192, 96, 96}};
// Auto: page pixels in use at the busiest moment seen at 2560x1440 (Japantown, ad distance turned up, 2027-01-01). Use is
// taken to follow the screen's pixel count; only 2560x1440 is measured.
constexpr double kBusiestUse1440 = 40.0e6;
constexpr double kPageFill = 0.98; // share of the page the plan may use
uint32_t g_poolCounts[kLowestTier + 1] = {};
uint32_t g_pageW = 4096, g_pageH = 4096;
uint32_t g_poolScreenW = 0, g_poolScreenH = 0;
std::string g_poolPlanText;
uint32_t g_poolSizeSetting = 0; // ini PoolSize: 0 Auto, 1 Low (4096 page), 2 Medium (8192x4096), 3 High (8192), 4 Ultra (16384x8192)
// Ad picks per slot: the ad each node wrapper last showed, and whether it went back to the fallback since.
struct SlotAd
{
    uint64_t ad = 0;
    bool fallbackSince = false;
};
std::mutex g_slotMutex;
std::unordered_map<const void*, SlotAd> g_slotAds;
// Distinct ad boards seen, by place key; a component whose position is local to its entity is counted by its wrapper
// object instead, which a re-stream counts again.
std::mutex g_boardMutex;
std::unordered_set<uint64_t> g_boardsSeen, g_boardsWindow;
std::unordered_set<const void*> g_localBoardsSeen, g_localBoardsWindow;
std::atomic<uint32_t> g_boardsUnknownKind{0};
std::atomic<uint32_t> g_adPicks{0}, g_adRepickSame{0}, g_adRepickRespawn{0}, g_adRepickLive{0};
// SameAdOnReturn: the ad last shown at each ad node's position, so a slot that goes live again shows it.
// Keyed by position, not wrapper, because the wrapper is freed when its sector streams out.
bool g_sameAdOnReturn = true;
// OwnAdPerBoard: boards placed as copies of one node share its definition, and the game writes a board's picked ad there. A copy
// that loads after the pick starts with that ad and joins its live instance (FindCompatibleInstance). 1 gives it a pick of its own.
bool g_ownAdPerBoard = true;
std::atomic<uint32_t> g_inheritedAds{0}, g_inheritedCleared{0};
// OverrideSetAds: a board set to one ad picks from its ad list instead. 1: only when that ad is also in an ad list and not one
// of kKeptSetAds. 2: every set ad. 0: off.
uint32_t g_overrideSetAds = 0;
std::atomic<uint32_t> g_setAds{0}, g_setAdsListed{0}, g_setAdsKept{0}, g_setAdsReplaced{0};
// AnimatedAds: a pick of a static ad record shows its _Animated twin instead (the same record but for the layout
// it loads). A twin with no layout for the board's shape leaves the static ad.
bool g_animatedAds = true;
std::atomic<uint32_t> g_adAnimated{0}, g_adAnimatedRefused{0}, g_adBrokenTwin{0};
std::atomic<uint32_t> g_adUnlisted{0}; // remembered ads dropped because the board's list no longer has them
// AdVariety: the plugin picks each new ad instead of the game: every ad of the board's group once, the one whose
// closest copy is farthest away first, an ad already shown on a board nearby last. DistrictGroups: a board on a district's ad group takes the group of the district it
// stands in. Either switch on replaces the game's pick.
bool g_adVariety = true;
bool g_testPattern = false;
std::atomic<uint32_t> g_misnamedFixed{0}; // boards given the ad their misspelt one meant, since the last summary
std::atomic<uint32_t> g_patternBoards{0}, g_patternRefused{0}, g_patternFixed{0}; // boards since the last summary
extern std::atomic<uint32_t> g_patternPictures, g_patternPicturesOdd;
extern std::atomic<uint64_t> g_patternPaintTicks, g_patternPaintMost;
bool g_unusedAds = true; // needs g_adVariety, whose pick reads the lists
bool g_districtGroups = true;
std::atomic<uint32_t> g_varietyPicks{0}, g_varietyUnused{0}, g_varietyAvoided{0}, g_varietyAllNearby{0}, g_varietyToGame{0},
    g_districtSwitched{0};
// Boards that show an ad, by wrapper, until their sector unloads: position, size (metres, the larger side of the
// mesh box) and the ad, its static record for an ad with an animated twin.
struct LiveBoard
{
    float x, y, z, size;
    uint64_t ad;
};
std::mutex g_liveBoardMutex;
std::unordered_map<const void*, LiveBoard> g_liveBoards;
float NearbyRadius(float aSize, float aOtherSize);
// RecoverStuckAds. The game leaves a board on its district image for good when its ad override holds no ad (it never
// joins the waiting list), when its ad's file does not load or has no layout for its shape (it is dropped or unregistered) and
// when no ad could be picked (it is taken off the list). Every registered board is kept here until the game unregisters it.
bool g_recoverStuckAds = true;
struct TrackedBoard
{
    uint32_t* block = nullptr; // the wrapper's reference block; one strong reference is held
    uint64_t ad = 0;           // the ad it was last given
    uint32_t misses = 0;       // sweeps in a row it was neither waiting nor live
    uint32_t tries = 0;        // times queued again without going live
    bool loadFailed = false;   // its last ad had no layout for its shape
};
std::mutex g_trackedMutex;
std::unordered_map<void*, TrackedBoard> g_tracked;
// Ads that failed on a board this session, by board shape (AdvertisementFormat): not picked again for that shape. An ad's
// file can be missing, or hold no layout for one shape its record lists. Guarded by g_trackedMutex.
std::unordered_map<uint64_t, uint32_t> g_unshowableShapes; // ad -> bit per shape
std::atomic<uint32_t> g_recoverEmpty{0}, g_recoverLoad{0}, g_recoverNoAd{0}, g_recoverLost{0}, g_recoverLive{0},
    g_recoverGaveUp{0}, g_recoverLines{0};
// Boards DistrictGroups has looked at, until their sector unloads.
std::mutex g_districtMutex;
std::unordered_set<const void*> g_districtDone;
// RedrawsPerFrame and RedrawsPerFrameMax: how many live ads the ad layer redraws a frame (WorldFluffLayer +0x1B3, a
// byte; the game holds 7). The budget is enough to empty the waiting queue in kRedrawClearFrames frames, kept between
// the two. Animated ads queue again every frame, so anything slower than one frame leaves the budget at its floor. Only in-view ads queue, first in first out, so a fixed budget starves animated ads at a low frame rate.
uint32_t g_redrawsPerFrame = 14;
uint32_t g_redrawsPerFrameMax = 32;
constexpr uint32_t kRedrawClearFrames = 1;
// SpawnsPerFrame: how many pending ads the ad layer may make live in one frame (WorldFluffLayer +0x1B2). The game holds 7.
constexpr size_t kLayerSpawnBudget = 0x1B2;
uint32_t g_spawnsPerFrame = 32;
// ShrinkTextures: an ad in view whose wanted texture is two or more sizes smaller than the one it holds may take a
// smaller one, giving the bigger texture back to the pool. The game's tick only ever offers bigger textures.
bool g_shrinkTextures = true;
bool g_tileBudget = false; // TileBudget, read at game start
bool g_tileReady = false;  // the tile map is set up for this pool
// SignMinSize: the smallest texture a street sign asks for, as a tier (kLowestTier + 1 = no floor). The game sizes by
// screen area as if the widget were square, so a wide sign gets a texture narrower than it is drawn. When no texture
// of the floor size is free, the pick takes the largest smaller one.
std::atomic<uint32_t> g_signFloorTier{kLowestTier + 1};
// The ad instance vtables, learnt from ad-layer instances queued for a redraw (static and animated ads are different
// classes). The texture requester is the instance; nothing with another vtable is read as one.
constexpr size_t kAdInstanceVtables = 8;
std::atomic<uintptr_t> g_adInstanceVtables[kAdInstanceVtables]{};

// ink::StreetSignInstance's vtable (names_by_address, game 2.5).
const build::Address kStreetSignVtableRva{0x3111d18, 0x45421c8};
bool IsSignInstance(const void* aInstance)
{
    return aInstance && Read<uintptr_t>(aInstance, 0) ==
                            reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + kStreetSignVtableRva;
}

// ink::WorldInstance's vtable: made only by ink::WorldLayer::CreateInstance (0x1405d151c), one per world widget component
// (computers, terminals, elevator panels and other in-world screens). They take textures from the same pool.
const build::Address kWorldInstanceVtableRva{0x3111dc8, 0x4541f08};
bool IsScreenInstance(const void* aInstance)
{
    return aInstance && Read<uintptr_t>(aInstance, 0) ==
                            reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + kWorldInstanceVtableRva;
}

// A screen instance's component and the entity that owns it. ink::WorldInstance +0x190 holds a handle to its
// world::ui::WorldLayerWidget (reference block +0x198); that wrapper holds the component at +0x08 (block +0x10), whose
// screenAreaMultiplier its screen-share code reads at +0x294 (0x140606dbc); ent::IComponent::owner is +0x50. Each
// object is read only while its block's strong count is above zero.
constexpr size_t kScreenWrapper = 0x190;
constexpr size_t kWrapperComponent = 0x08;
constexpr size_t kComponentName = 0x40;
constexpr size_t kComponentOwner = 0x50;
const void* ScreenComponent(const void* aInstance)
{
    const void* wrapper = Read<const void*>(aInstance, kScreenWrapper);
    const auto* wrapperBlock = Read<const uint32_t*>(aInstance, kScreenWrapper + 8);
    if (!wrapper || !wrapperBlock || *wrapperBlock == 0)
    {
        return nullptr;
    }
    const void* component = Read<const void*>(wrapper, kWrapperComponent);
    const auto* componentBlock = Read<const uint32_t*>(wrapper, kWrapperComponent + 8);
    return component && componentBlock && *componentBlock > 0 ? component : nullptr;
}

// A vehicle's own displays (interior_ui, wheel_ui, door screens). From the driver's seat the camera is inside the
// component's screen rectangle, so it covers 60 to 100% of the screen while the display itself is small, and would take
// a 2048 px texture for the whole drive. They are held to kVehicleScreenTier.
constexpr uint32_t kVehicleScreenTier = 1; // 1024 px
bool IsVehicleScreen(const void* aInstance)
{
    static RED4ext::CClass* const vehicleClass = RED4ext::CRTTISystem::Get()->GetClass("vehicleBaseObject");
    const void* component = ScreenComponent(aInstance);
    auto* owner = component ? Read<RED4ext::ISerializable*>(component, kComponentOwner) : nullptr;
    if (!owner || !vehicleClass)
    {
        return false;
    }
    RED4ext::CClass* type = owner->GetNativeType();
    return type && type->IsA(vehicleClass);
}
std::mutex g_vehicleCapMutex;
std::unordered_set<const void*> g_vehicleScreensCapped; // this window

bool IsAdInstanceVtable(uintptr_t aVtable)
{
    for (const auto& known : g_adInstanceVtables)
    {
        const uintptr_t v = known.load();
        if (v == aVtable)
        {
            return true;
        }
        if (v == 0)
        {
            return false;
        }
    }
    return false;
}

// The three kinds of requester that share the pool. Every log line that splits by kind uses this.
enum ReqClass : uint32_t
{
    kClassAd,
    kClassSign,
    kClassScreen,
    kClassOther,
    kClassCount
};
constexpr const char* kClassNames[kClassCount] = {"ads", "signs", "screens", "other"};
ReqClass ClassOf(const void* aRequester)
{
    if (!aRequester)
    {
        return kClassOther;
    }
    if (IsAdInstanceVtable(Read<uintptr_t>(aRequester, 0)))
    {
        return kClassAd;
    }
    if (IsSignInstance(aRequester))
    {
        return kClassSign;
    }
    return IsScreenInstance(aRequester) ? kClassScreen : kClassOther;
}
// Picks by kind since the last summary: got a texture, refused by this hook, ended with no texture, noted as demand.
std::atomic<uint32_t> g_pickGot[kClassCount]{}, g_pickBlocked[kClassCount]{}, g_pickNoTexture[kClassCount]{},
    g_pickDemand[kClassCount]{};

void LearnAdInstanceVtable(uintptr_t aVtable)
{
    for (auto& known : g_adInstanceVtables)
    {
        uintptr_t v = known.load();
        if (v == aVtable)
        {
            return;
        }
        if (v == 0 && known.compare_exchange_strong(v, aVtable))
        {
            return;
        }
        if (v == aVtable)
        {
            return;
        }
    }
}
// Node instance vtables, learnt from the nodes of node wrappers seen in IsInCameraFrustum.
std::atomic<uintptr_t> g_nodeInstanceVtables[8]{};

bool IsNodeInstanceVtable(uintptr_t aVtable)
{
    for (const auto& known : g_nodeInstanceVtables)
    {
        const uintptr_t v = known.load();
        if (v == aVtable)
        {
            return aVtable != 0;
        }
        if (v == 0)
        {
            return false;
        }
    }
    return false;
}

void LearnNodeInstanceVtable(uintptr_t aVtable)
{
    for (auto& known : g_nodeInstanceVtables)
    {
        uintptr_t v = known.load();
        if (v == aVtable || (v == 0 && known.compare_exchange_strong(v, aVtable)) || v == aVtable)
        {
            return;
        }
    }
}
// RedrawNewFirst: an instance that came into view is redrawn before the rest of the queue. Until its first redraw a
// new instance shows whatever its pool texture last held: another ad, or a street sign of the same size.
bool g_redrawNewFirst = true;
std::mutex g_firstMutex;
std::unordered_set<const void*> g_redrawFirst;
std::atomic<uint32_t> g_movedFirst{0};
// Texture priority. An ad out of view keeps its render texture until an ad in view is refused one; then the farthest
// out-of-view ad holding a texture the in-view ad can use gives it up, one of the size it wants first. Street signs
// keep theirs out of view too, and give them only to this pass.
struct TextureDemand
{
    uint32_t wanted;      // the tier the in-view ad wants
    uint32_t largestTier; // the smallest texture it accepts: the held tier minus one for an upgrade, else the lowest
    uint8_t kind;         // 0 first pick, 1 upgrade, 2 spawn blocked by an empty pool
    bool sign;            // a street sign, not an ad
};
std::mutex g_demandMutex;
std::unordered_map<const void*, TextureDemand> g_demand; // in-view instance or pending wrapper -> what it needs
std::vector<float> g_givenDistances;                    // under g_demandMutex: distance of each ad that gave one up
constexpr size_t kMaxPriorityReleases = 16;             // textures freed in one release pass
// Low-water mark, per size below the scarce sizes: each size with at least kLowWaterSizeMin textures keeps
// 1/kLowWaterShare of them free, at least one. 2048 and 1024 are left to the scarce scan, which frees one only when
// something in view needs it, so a big ad is not stripped of its texture ahead of time. A size below it is refilled by the farthest out-of-view ads holding that size, at most
// kMaxLowWaterReleases a pass, so a sign, screen or ad never meets a size with nothing free.
constexpr uint32_t kLowWaterShare = 32;
constexpr uint32_t kLowWaterSizeMin = 4;
constexpr size_t kMaxLowWaterReleases = 8;
// Only an ad or sign out of view long enough to reach the game's release count (+0xA0, held at 119 by this plugin)
// gives a texture to any pass (low-water, scarce, in-view demand), so turning away and back does not hand textures
// round. About 2 s at 60 fps: one tick a frame. A pass that is still short
// after giving back means the shortage is in view, and the mark then waits kLowWaterBackoffMs.
constexpr uint32_t kOutOfViewTicks = 0x77;
constexpr ULONGLONG kLowWaterBackoffMs = 3000;
std::atomic<ULONGLONG> g_lowWaterBackoffUntil{0};
std::atomic<uint32_t> g_lowWaterBackoffs{0};
std::atomic<uint32_t> g_lowWaterPasses{0}, g_lowWaterReleased{0}, g_lowWaterShort{0}, g_lowWaterTarget{0},
    g_lowWaterFreeMin{UINT32_MAX};
// Scarce sizes: 2048 and 1024 px, too few textures for the low-water mark to keep one free. When a requester wants a
// size one step bigger than it holds and none of that size is free, the game's tick skips the pick (0x1406ff684 tests the
// wanted size first), so the need never reaches the pick or the demand list. Every kScarceScanMs the release pass looks
// for in-view requesters (screens, ads, signs) that want a scarce size bigger than they hold with none free. Each one
// takes the texture of the farthest out-of-view ad holding that size, once that ad is past kOutOfViewTicks, so turning
// away and back never gives a big texture up. At most kMaxScarceReleases a scan.
// Answers that differ from the game's index test of the free-size check since the last summary: the tick now picks where it skipped, and the
// other way round.
std::atomic<uint32_t> g_tierFreeCalls{0}, g_tierFreeNowYes{0}, g_tierFreeNowNo{0};
constexpr uint32_t kScarceTiers = 2;
constexpr ULONGLONG kScarceScanMs = 250;
constexpr uint32_t kMaxScarceReleases = 2;
std::atomic<ULONGLONG> g_lastScarceScan{0};
std::atomic<uint32_t> g_scarceScans{0};
std::atomic<uint32_t> g_scarceWant[kScarceTiers][4]{}; // per scan, by requester kind (ReqClass order)
std::atomic<uint32_t> g_scarceReleased[kScarceTiers]{}, g_scarceNoneToGive[kScarceTiers]{};
// Holders of each scarce size at the last scan.
enum ScarceHolder : uint32_t
{
    kHoldAdInView,
    kHoldAdOutEarly,
    kHoldAdOutPast,
    kHoldScreenInView,
    kHoldScreenOut,
    kHoldSign,
    kHoldOther,
    kHoldKinds
};
std::atomic<uint32_t> g_scarceHolders[kScarceTiers][kHoldKinds]{};
// Textures given back by out-of-view instances, by the pass that gave them and the size.
enum ReleasePass : uint8_t
{
    kPassLowWater,
    kPassDemand,
    kPassScarce,
    kPassCount
};
constexpr const char* kPassNames[kPassCount] = {"low-water", "in-view demand", "scarce"};
std::atomic<uint32_t> g_releasedBy[kPassCount][8]{};
// An instance that gave its texture up, until it shows its own picture again in view: the time from coming into view to
// that picture is what a player sees on the fallback. Diagnostics only.
struct ReleasedInstance
{
    ULONGLONG at;
    ULONGLONG inViewAt; // 0 until it comes into view
    uint8_t tier;
    uint8_t pass;
};
constexpr ULONGLONG kLookBackGiveUpMs = 10000;
constexpr ULONGLONG kReleasedForgetMs = 300000;
std::mutex g_releasedMutex;
std::unordered_map<const void*, ReleasedInstance> g_released;
std::vector<uint32_t> g_lookBackMs[kPassCount][2]; // under g_releasedMutex: by pass, [0] scarce size, [1] smaller
std::atomic<uint32_t> g_releasedGone{0}, g_lookBackGaveUp{0}, g_lookBackTurnedAway{0};
std::atomic<uint32_t> g_lookBackOnFallback{0}; // this window: released ads seen on the fallback before their own picture
// Milliseconds a game tick out of view lasts, from one out-of-view ad followed through 60 ticks.
struct TickProbe
{
    const void* instance;
    uint32_t ticks;
    ULONGLONG at;
};
TickProbe g_tickProbe{nullptr, 0, 0};
std::atomic<float> g_msPerTick{0.0f};
constexpr uint32_t kTickProbeSpan = 60;
std::atomic<uint32_t> g_demandSigns{0}; // in-view street signs refused a texture; g_demandKind counts the ads
std::atomic<uint32_t> g_demandKind[3]{}, g_demandFree{0}, g_givenSameSize{0}, g_givenOtherSize{0}, g_demandUnmet{0};
std::atomic<uint32_t> g_spawnPoolEmpty{0};
std::atomic<uint32_t> g_refusedShrink{0}, g_refusedNotAd{0}, g_refusedOutOfView{0};
std::atomic<uint32_t> g_refusedScreen{0}, g_refusedScreenWanted{kLowestTier}; // screens' refused picks, the last wanted tier
std::atomic<uint32_t> g_fallbackBound{0}, g_fallbackNotBound{0};
std::atomic<uint32_t> g_givenSkippedSize{0};
std::atomic<uint32_t> g_upgradesBlockedNoNeed{0}, g_upgradesBlockedOutOfView{0}, g_shrinkNoneBetween{0};
// Refused re-picks by what made the tick ask: [out of view, in view] x [wants bigger, same size, smaller].
std::atomic<uint32_t> g_refusedRepickBy[2][3]{};
std::mutex g_refusedRepickMutex;
std::unordered_set<const void*> g_refusedRepickers;
// When an in-view ad last needed a size that neither a free texture nor an out-of-view ad could give (ServeTextureDemand).
// An in-view ad shrinks only while another needs the size it holds: a shrink nobody needs is a downgrade on screen.
constexpr ULONGLONG kTierNeedMs = 1500;
std::atomic<ULONGLONG> g_tierNeededAt[kTiers]{};
std::atomic<uint32_t> g_shrinkNotNeeded{0};
std::atomic<uint32_t> g_secondsDropped{0};
// What a player sees, from the log. Low quality: in-view ads sampled every kQualityEvery ad-layer frames, the size they hold
// against the size they want. Flicker: every change of the picture bound to an in-view ad's meshes.
constexpr uint32_t kQualityEvery = 30;
std::mutex g_seenMutex;
double g_lowOneSec = 0, g_lowTwoSec = 0, g_fallbackSec = 0, g_okSec = 0;
uint32_t g_qualitySamples = 0;
std::string g_worstNow;
// Street signs in view, the same test as ads: sign-seconds at the wanted size or larger, one size small, two or more,
// and with no texture; and the last sample's coverage and worst signs.
double g_signOkSec = 0, g_signOneSec = 0, g_signTwoSec = 0, g_signNoneSec = 0;
std::string g_signNow;
// Screens with a binding at the last quality sample: count, in view, and each one's coverage, wanted and held size.
std::string g_screenNow;
double g_screenOkSec = 0, g_screenOneSec = 0, g_screenTwoSec = 0, g_screenNoneSec = 0;
// The last pick the game asked for, per screen: shows whether a screen held below its wanted size is ever re-picked.
struct ScreenPick
{
    ULONGLONG at;
    uint32_t calls; // since the last summary
    uint32_t maxTier;
    uint32_t wanted;
    int32_t got;    // tier, -1 none
    uint8_t blocked;
};
std::mutex g_screenPickMutex;
std::unordered_map<const void*, ScreenPick> g_screenPicks;
std::atomic<uint32_t> g_screenPickLines{0};
constexpr uint32_t kMaxScreenPickLines = 300;
std::unordered_set<const void*> g_screenLayoutLogged; // under g_screenPickMutex

// Diagnostics: what a screen instance belongs to: the component's name, its owner's class, and whether the vehicle cap
// applies.
std::string ScreenOwnerText(const void* aInstance)
{
    const void* component = ScreenComponent(aInstance);
    if (!component)
    {
        return "component not readable";
    }
    const auto name = Read<RED4ext::CName>(component, kComponentName);
    auto* owner = Read<RED4ext::ISerializable*>(component, kComponentOwner);
    RED4ext::CClass* type = owner ? owner->GetNativeType() : nullptr;
    return Fmt("component %s, owner %s%s", name.IsNone() ? "?" : name.ToString(),
               type ? type->GetName().ToString() : "none", IsVehicleScreen(aInstance) ? ", a vehicle: held to 1024 px" : "");
}
struct PictureStat
{
    ULONGLONG times[4];
    uint8_t next;
    uint32_t changes;
    bool flickered;
    std::string history; // the latest changes: tenths of a second since the first, kind, size shown, size wanted
    ULONGLONG first;
    // Read while the instance is live. The key is never dereferenced later: the game frees released instances.
    float pos[3];
    bool hasPos;
};
std::unordered_map<const void*, PictureStat> g_pictures; // under g_seenMutex
uint32_t g_pictureChanges = 0, g_flickerAds = 0, g_toFallbackInView = 0;
// Picture changes on in-view ads by kind, from the area of the rectangle the meshes show (requester +0x18, four floats).
std::unordered_map<const void*, float> g_shownArea; // under g_seenMutex
uint32_t g_changeBigger = 0, g_changeSmaller = 0, g_changeSameSize = 0, g_changeFromFallback = 0, g_changeSizeUnknown = 0;
uint32_t g_rectLines = 0;
// The last pick the game made for each requester, read when a quality sample finds an in-view ad two or more sizes small.
// DTRequester +0x48 is the replacement waiting for the ad's redraw (HasReplacementAwaiting, 0x1406ff430); the texture tick
// skips a requester while it is set.
constexpr size_t kRequesterReplacement = 0x48;
struct LastPick
{
    ULONGLONG at;
    uint32_t maxTier, wanted, got;
    uint16_t freeTier[kTiers];
};
std::mutex g_lastPickMutex;
std::unordered_map<const void*, LastPick> g_lastPick; // under g_lastPickMutex
uint32_t g_smallSwapWaiting = 0, g_smallNoPick = 0, g_smallRefused = 0, g_smallRefusedFreeAbove = 0, g_smallGotSmaller = 0,
         g_smallGotWanted = 0; // under g_seenMutex
std::string g_smallRefusedLast; // under g_seenMutex
std::unordered_map<const void*, uint8_t> g_lastWanted; // SampleQuality only: instance -> wanted tier when last in view
std::string g_demandNow;                               // under g_seenMutex
uint32_t g_wrongPictureAds = 0, g_wrongPictureSigns = 0; // under g_seenMutex: sightings over the samples
std::string g_animatedNow;                               // under g_seenMutex: animated ads at the last sample
// AddInstanceToRedraw (0x1406fed80) sets this byte while the instance is in view and clears it out of view;
// RefreshComponentsRenderTarget binds nothing while it is clear, the fallback included.
constexpr size_t kInstanceBindAllowed = 0xA4;
std::atomic<uint32_t> g_distNode{0}, g_distComponent{0}, g_distUnknown{0};
float g_componentLocal[3] = {}, g_componentWorld[3] = {};
std::atomic<uint32_t> g_freePerTier[8]{};
std::atomic<uint32_t> g_countPerTier[8]{};
// ShrinkTextures waits until an ad has wanted the smaller size for kShrinkHoldMs without a break.
constexpr ULONGLONG kShrinkHoldMs = 500;
std::mutex g_shrinkMutex;
struct ShrinkWait { ULONGLONG since; ULONGLONG seen; };
constexpr ULONGLONG kShrinkGapMs = 250;
std::unordered_map<const void*, ShrinkWait> g_shrinkSince; // requester -> first and latest tick it wanted the smaller size
std::atomic<uint32_t> g_texturesKept{0}, g_texturesReleasedOutOfView{0}, g_texturesReleasedOther{0};
std::atomic<uint32_t> g_signTexturesKept{0};
// Textures given back while the giver's meshes were last bound to them (in view, out of view), and held-back textures
// returned to the pool while some board's meshes were last bound to them. Diagnostics only.
std::atomic<uint32_t> g_releasedWhileShownInView{0}, g_releasedWhileShownOutOfView{0}, g_returnedWhileShown{0};
// DrawBeforeShow: a mesh is bound to a new texture only when its instance is popped for the draw into it; until then
// it keeps its current picture. The texture a swap gives back stays out of the free list for kHoldFrames ad-layer
// frames, so no other ad draws into it while a mesh may still show it.
bool g_drawBeforeShow = true;
constexpr uint32_t kHoldFrames = 2;
using RefreshFn = void (*)(void*);
std::mutex g_bindMutex;
std::unordered_map<const void*, uint64_t> g_boundTexture; // instance -> ShownKey last bound to its meshes (0 none)
std::unordered_map<void*, RefreshFn> g_pendingBind;          // instance -> the refresh to run at its draw
struct HeldTexture
{
    void* manager;
    uint32_t index;
    uint32_t frame;
};
std::vector<HeldTexture> g_heldTextures; // under g_bindMutex
constexpr uint32_t kPruneFrames = 120;
std::atomic<uint32_t> g_pendingBindsPruned{0}; // binds dropped because their instance was no longer live
// The pick's limit is the largest tier index it accepts, so the smallest size: 6 (any) for a first pick, 0xFFFFFFFF for
// the re-pick of a 2048 px holder.
std::string PickLimitText(uint32_t aMaxTier)
{
    return aMaxTier == UINT32_MAX ? std::string("any size (holds 2048 px)")
           : aMaxTier >= kLowestTier ? std::string("any size (first pick)")
                                     : Fmt("%u px or larger", kTopSize >> aMaxTier);
}

uint32_t HeldBackCount()
{
    std::lock_guard<std::mutex> lock(g_bindMutex);
    return static_cast<uint32_t>(g_heldTextures.size());
}
std::atomic<uint32_t> g_adLayerFrame{0};
// Frames between two redraws of one ad (1, 2, 3, 4 or more), and redraw requests that found the ad still queued
// (+0x94, set by AddInstanceToRedraw and cleared by its draw job).
std::atomic<uint32_t> g_redrawGap[4]{};
std::atomic<uint32_t> g_addWhileQueued{0}, g_addCalls{0};
std::unordered_map<const void*, uint32_t> g_lastRedrawFrame;
// Frame time, from one ad layer draw to the next (once a frame), in 0.5 ms bins; the last bin takes everything longer.
// Diagnostics only. A gap over kFrameGapMs (a loading screen, the game paused) is counted apart and left out.
constexpr uint32_t kFrameBins = 400;
constexpr double kFrameBinMs = 0.5;
constexpr double kFrameGapMs = 1000.0;
std::atomic<uint32_t> g_frameBins[kFrameBins]{};
std::atomic<uint32_t> g_frameGaps{0};
std::atomic<uint64_t> g_frameGapMs{0}; // their length
std::atomic<uint64_t> g_frameMaxUs{0};
int64_t g_frameLastQpc = 0; // ad layer draw thread only
std::atomic<uint32_t> g_bindsHeld{0}, g_bindsApplied{0}, g_bindsAtOnce{0}, g_texturesHeldBack{0}, g_texturesReturned{0};
// AddInstanceToRedraw binds the district fallback to every board of an ad that came into view, until its draw runs.
// The instance being queued on this thread, so the fallback hook can tell that call apart.
thread_local const void* t_redrawInstance = nullptr;
std::atomic<uint32_t> g_redrawFallbacksKept{0}, g_redrawFallbacksShown{0};
std::atomic<uint32_t> g_redrawFallbackWhy[5]{};
// Pending in-view ads by wrapper kind: a world ad node (node wrapper) or an ad component placed in an entity template
// (component wrapper). The node-only hooks (box retry, occlusion, in-frustum, SameAdOnReturn's place key) reach the first.
const build::Address kNodeWrapperVtableRvaEarly{0x3045cb0, 0x46d53c8};
const build::Address kComponentWrapperVtableRvaEarly{0x3045b50, 0x46d5648};
std::atomic<uint32_t> g_pendingNodeWrappers{0}, g_pendingComponentWrappers{0}, g_pendingOtherWrappers{0};

// Diagnostics: ads in view that AddInstanceToRedraw refused. The game queues an ad only once its widget tree has
// loaded (Widget::AreResourcesLoaded, vfunc +0x150 on each child at [instance+0x80]+0x1d0); until then it is never
// drawn, so a pending swap is never applied. What is known of each ad is copied at the refusal, so the summary reads
// nothing from an instance that may since have been freed.
constexpr size_t kInstanceWidget = 0x80;
constexpr size_t kWidgetResourcesLoadedSlot = 0x150;
struct RefusedAd
{
    ULONGLONG since;
    ULONGLONG last;
    uint32_t calls;
    bool resources; // the widget said its resources are not loaded
    bool positioned;
    float position[3];
    uint64_t ad;
    uint32_t boards;
    std::string culprit; // the deepest widget that says it has not loaded: its class, and an image's atlas path hash
};
std::mutex g_refusedMutex;

// The widget's children: [widget+0x1d0] is an array (data, count at +0xc) of 0x60-byte entries whose first 16 bytes
// are a handle (object, then a block whose first uint32 is the strong count). The game skips an entry whose handle is
// empty, as this does.
constexpr size_t kWidgetChildren = 0x1d0;
bool WidgetLoaded(void* aWidget)
{
    using LoadedFn = bool (*)(void*);
    return reinterpret_cast<LoadedFn>(Read<void* const*>(aWidget, 0)[kWidgetResourcesLoadedSlot / 8])(aWidget);
}
// A widget's name (inkWidget.name), read through RTTI.
std::string WidgetName(void* aWidget)
{
    auto* type = static_cast<RED4ext::ISerializable*>(aWidget)->GetNativeType();
    RED4ext::CProperty* name = type ? type->GetProperty("name") : nullptr;
    return name ? Read<RED4ext::CName>(aWidget, name->valueOffset).ToString() : "?";
}
std::string UnloadedWidget(void* aWidget, int aDepth)
{
    const std::string here = WidgetName(aWidget) + "/";
    const auto* list = Read<const uint8_t*>(aWidget, kWidgetChildren);
    const uint32_t count = list ? Read<uint32_t>(list, 0xc) : 0;
    const auto* data = list ? Read<const uint8_t*>(list, 0) : nullptr;
    for (uint32_t i = 0; aDepth < 8 && data && i < count && i < 64; ++i)
    {
        const auto* block = Read<const uint32_t*>(data + i * 0x60, 8);
        auto* child = Read<void*>(data + i * 0x60, 0);
        if (!block || *block == 0 || !child || WidgetLoaded(child))
        {
            continue;
        }
        return here + UnloadedWidget(child, aDepth + 1);
    }
    // No child is the cause, so this widget is: name its class, and the atlas it waits for when it has one
    // (inkImageWidget and inkQuadShapeWidget both carry a textureAtlas path hash).
    auto* type = static_cast<RED4ext::ISerializable*>(aWidget)->GetNativeType();
    std::string text = type ? type->GetName().ToString() : "unknown";
    if (RED4ext::CProperty* atlas = type ? type->GetProperty("textureAtlas") : nullptr)
    {
        text += Fmt(" atlas 0x%llx", static_cast<unsigned long long>(Read<uint64_t>(aWidget, atlas->valueOffset)));
    }
    return WidgetName(aWidget) + " " + text + Fmt(" (depth %d)", aDepth);
}
std::unordered_map<const void*, RefusedAd> g_refused; // instance -> its current run of refusals
std::atomic<uint32_t> g_refusedResources{0}, g_refusedOther{0}, g_redrawQueued{0};
std::vector<RefusedAd> g_refusedEnded; // runs that ended this window (the ad was queued), under g_refusedMutex

void NoteRedrawAnswer(const uint8_t* aInstance)
{
    const ULONGLONG now = PlayMs();
    if (Read<uint32_t>(aInstance, 0x94) != 0)
    {
        ++g_redrawQueued;
        std::lock_guard<std::mutex> lock(g_refusedMutex);
        if (auto it = g_refused.find(aInstance); it != g_refused.end())
        {
            it->second.last = now;
            if (g_refusedEnded.size() < 256)
            {
                g_refusedEnded.push_back(it->second);
            }
            g_refused.erase(it);
        }
        return;
    }
    bool resources = false;
    auto* widget = Read<uint8_t*>(aInstance, kInstanceWidget);
    if (widget)
    {
        resources = !WidgetLoaded(widget);
    }
    ++(resources ? g_refusedResources : g_refusedOther);
    std::lock_guard<std::mutex> lock(g_refusedMutex);
    auto [it, fresh] = g_refused.try_emplace(aInstance);
    RefusedAd& r = it->second;
    if (fresh)
    {
        if (g_refused.size() > 4096)
        {
            g_refused.clear();
            return;
        }
        r = RefusedAd{now, now, 0, resources, false, {}, 0, 0, {}};
        if (resources && widget)
        {
            r.culprit = UnloadedWidget(widget, 0);
        }
        const auto* list = Read<const uint8_t*>(aInstance, kInstanceWrappersEarly);
        r.boards = Read<uint32_t>(aInstance, kInstanceWrapperCountEarly);
        const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        std::lock_guard<std::mutex> slots(g_slotMutex);
        for (uint32_t i = 0; list && i < r.boards && i < 16; ++i)
        {
            const auto* wrapper = Read<const uint8_t*>(list + i * 0x10, 0);
            if (!wrapper)
            {
                continue;
            }
            if (auto slot = g_slotAds.find(wrapper); slot != g_slotAds.end() && slot->second.ad && !r.ad)
            {
                r.ad = slot->second.ad;
            }
            const auto block = Read<const uint32_t*>(wrapper, kWrapperNodeRef);
            const auto* node = Read<const uint8_t*>(wrapper, kWrapperNode);
            if (!r.positioned && Read<uintptr_t>(wrapper, 0) == base + kNodeWrapperVtableRvaEarly && node && block && *block)
            {
                for (int k = 0; k < 3; ++k)
                {
                    r.position[k] = Read<float>(node, kNodePosition + 4 * k);
                }
                r.positioned = true;
            }
        }
    }
    r.last = now;
    r.resources = r.resources || resources;
    ++r.calls;
}

// One summary line: refusals this window, and the ads refused longest, still waiting or queued at last.
std::string RefusedSummary()
{
    const ULONGLONG now = PlayMs();
    std::vector<RefusedAd> longest;
    size_t open = 0, openResources = 0;
    {
        std::lock_guard<std::mutex> lock(g_refusedMutex);
        // A run with no refusal for 1 s ended without being queued (the ad left view or the layer).
        for (auto it = g_refused.begin(); it != g_refused.end();)
        {
            if (now - it->second.last > 1000)
            {
                it = g_refused.erase(it);
                continue;
            }
            ++open;
            openResources += it->second.resources ? 1 : 0;
            longest.push_back(it->second);
            ++it;
        }
        longest.insert(longest.end(), g_refusedEnded.begin(), g_refusedEnded.end());
        g_refusedEnded.clear();
    }
    std::sort(longest.begin(), longest.end(),
              [](const RefusedAd& a, const RefusedAd& b) { return a.last - a.since > b.last - b.since; });
    std::string text = Fmt("\n  redraw refused, ads in view: widget resources not loaded %u, other %u calls (queued %u); "
                           "refused now %zu (%zu for resources); longest:",
                           g_refusedResources.exchange(0), g_refusedOther.exchange(0), g_redrawQueued.exchange(0), open,
                           openResources);
    for (size_t i = 0; i < longest.size() && i < 5; ++i)
    {
        const RefusedAd& r = longest[i];
        text += Fmt("%s %llu ms%s, %u calls, %u boards, ad 0x%llx at %s%s", i ? ";" : "",
                    static_cast<unsigned long long>(r.last - r.since), r.resources ? " (resources)" : "", r.calls, r.boards,
                    static_cast<unsigned long long>(r.ad),
                    r.positioned ? Fmt("(%.1f, %.1f, %.1f)", r.position[0], r.position[1], r.position[2]).c_str()
                                 : "a component",
                    r.culprit.empty() ? "" : (", waits on " + r.culprit).c_str());
    }
    if (longest.empty())
    {
        text += " none";
    }
    return text;
}
// CreateInstance failures: wrapper -> when it first failed, and the waits of ads that then went live.
std::mutex g_createMutex;
std::unordered_map<const void*, ULONGLONG> g_createFailSince;
std::vector<uint32_t> g_createWaitMs;
std::atomic<uint32_t> g_createFails{0}, g_createCalls{0};
// Watched slots whose ad was set and not yet redrawn: wrapper -> when the ad was set.
std::mutex g_watchAdMutex;
std::unordered_map<const void*, ULONGLONG> g_watchAdSetAt;
std::atomic<uint32_t> g_shrinkTries{0}, g_shrunk{0};
// ReleaseOutOfView 3: wrappers of ads in view that found the layer at its cap since the last release pass.
std::mutex g_wantMutex;
std::unordered_set<const void*> g_wantSlot;
std::atomic<uint32_t> g_releasedOnDemand{0}, g_releaseHeld{0}, g_inViewAtCap{0}, g_inViewCalls{0};
std::atomic<uint32_t> g_releasedUnderDelay{0}; // live slots taken from ads out of view for less than kOutOfViewTicks
// Diagnostics: the game function that called SetFallbackTextureForComponent, by rva, since the last summary.
struct FallbackCaller
{
    uint32_t count = 0;
    uint32_t rva[3] = {};
};
std::mutex g_fallbackCallerMutex;
std::unordered_map<uint64_t, FallbackCaller> g_fallbackCallers;
std::unordered_map<uint64_t, uint64_t> g_adByPlace; // under g_slotMutex
std::atomic<uint32_t> g_adKept{0};
std::atomic<uint32_t> g_componentPicks{0}, g_componentLocalOnly{0};
std::atomic<uint32_t> g_adPickLines{0};

std::atomic<void*> g_signLayer{nullptr};
std::atomic<uint32_t> g_signFallbacks{0};
std::atomic<uint32_t> g_signSpawnAsks{0}; // StreetSignsLayer::CanSpawnComponent asks
// Street sign frustum tests since the last summary: passed, failed with the component's +0x88 bit 2 clear, failed the
// frustum test with it set, failed with no component.
std::atomic<uint32_t> g_signFrustumPass{0}, g_signFrustumNoBit{0}, g_signFrustumOutside{0}, g_signFrustumNoComponent{0};
// Sign wrapper frustum updates (+0x90) from the pending loop and from anywhere else, by answer.
std::atomic<uint32_t> g_signPendingIn{0}, g_signPendingOut{0}, g_signOtherIn{0}, g_signOtherOut{0};
std::atomic<uintptr_t> g_signOtherCaller{0};
std::atomic<uint32_t> g_signMax{0};
std::atomic<uint32_t> g_boxRetries{0};
// Component query-box moves since the last summary: accepted, refused (and queued for retry), no answer seen.
std::atomic<uint32_t> g_compBoxAccepted{0}, g_compBoxRefused{0}, g_compBoxNoAnswer{0};
// Arrival trace: for 10 s after the first refused ad box move (and at most every 30 s), one line every 250 ms.
std::atomic<ULONGLONG> g_traceUntil{0}, g_traceNext{0}, g_traceStart{0};
std::atomic<uint32_t> g_trRefused{0}, g_trAccepted{0}, g_trSwaps{0}, g_trResets{0}, g_trCull{0}, g_trInView{0},
    g_trLive{0}, g_trFrames{0}, g_trCounterMax{0};
std::atomic<uint64_t> g_totalBoxRetries{0};
std::atomic<uint32_t> g_doCullCalls{0}, g_cullJobCalls{0}, g_swapCalls{0}, g_swapResets{0}, g_pendingCalls{0};
std::atomic<void*> g_qob{nullptr};
std::atomic<uint32_t> g_qobAdPending{0};
std::atomic<uint32_t> g_qobAdCulled{0};
std::atomic<uint32_t> g_qobAdSeen{0};
std::atomic<void*> g_adLayer{nullptr};
std::atomic<void*> g_manager{nullptr};
std::atomic<uint32_t> g_fallbacksAtCap{0};   // since the last summary
std::atomic<uint32_t> g_maxInstances{0};     // since the last summary
std::atomic<ULONGLONG> g_lastSummary{0};
std::atomic<bool> g_summaryBusy{false};
std::atomic<uint32_t> g_eventLines{0};

// An ad that gave its texture or its live slot up comes back at the size it held, not the size its first sliver of
// screen asks for: while it holds no texture, its place's remembered size (kRememberMs) raises its wanted size.
struct RememberedSize
{
    uint32_t tier;
    ULONGLONG at;
};
constexpr ULONGLONG kRememberMs = 20000;
std::mutex g_rememberMutex;
std::unordered_map<uint64_t, RememberedSize> g_rememberedSize; // place key -> the size held when it was taken
std::atomic<uint32_t> g_rememberedRaised{0}, g_rememberedSame{0};
uint32_t RememberedTier(const void* aInstance);
void RememberSize(const void* aInstance, uint32_t aTier);
bool IsAdInstanceVtable(uintptr_t aVtable);

// Coverage is a percentage of the screen. Tier i is wanted when the ad covers more pixels than
// tier i+1 holds texels, as in the game, but against the current screen size.
uint32_t WantedTierAt(const void* aManager, const void* aRequester, float aCoverage);
uint32_t WantedTier(const void* aManager, const void* aRequester)
{
    return WantedTierAt(aManager, aRequester, Read<float>(aRequester, kReqCoverage));
}

// The tier for a coverage, before the requester's mip-bias clamp.
uint32_t TierForCoverage(const void* aManager, float aCoverage)
{
    const double pixels = static_cast<double>(aCoverage) * 0.01 *
                          Read<float>(aManager, kMgrScreenW) * Read<float>(aManager, kMgrScreenH);
    uint32_t wanted = kLowestTier;
    for (uint32_t i = 0; i < kLowestTier; ++i)
    {
        const double next = static_cast<double>(kTopSize >> (i + 1));
        if (pixels > next * next)
        {
            wanted = i;
            break;
        }
    }
    return wanted;
}

uint32_t WantedTierAt(const void* aManager, const void* aRequester, float aCoverage)
{
    uint32_t wanted = TierForCoverage(aManager, aCoverage);
    const uint32_t signFloor = g_signFloorTier.load(std::memory_order_relaxed);
    if (signFloor <= kLowestTier && wanted > signFloor && IsSignInstance(aRequester))
    {
        wanted = signFloor;
    }
    if (wanted < kVehicleScreenTier && IsScreenInstance(aRequester) && IsVehicleScreen(aRequester))
    {
        wanted = kVehicleScreenTier;
        if (g_diagnostics)
        {
            std::lock_guard<std::mutex> lock(g_vehicleCapMutex);
            if (g_vehicleScreensCapped.size() < 256)
            {
                g_vehicleScreensCapped.insert(aRequester);
            }
        }
    }
    if (!Read<const void*>(aRequester, kRequesterTexture) && IsAdInstanceVtable(Read<uintptr_t>(aRequester, 0)))
    {
        const uint32_t remembered = RememberedTier(aRequester);
        if (remembered < wanted)
        {
            wanted = remembered;
            ++g_rememberedRaised;
        }
        else if (remembered == wanted)
        {
            ++g_rememberedSame;
        }
    }
    const uint32_t minTier = Read<uint32_t>(aRequester, kReqMinBias);
    const uint32_t maxTier = kLowestTier - Read<uint32_t>(aRequester, kReqMaxBias);
    if (wanted < minTier)
    {
        wanted = minTier;
    }
    if (wanted > maxTier)
    {
        wanted = maxTier;
    }
    return wanted;
}

void LogPool(const void* aManager, const char* aWhen)
{
    const auto tiers = Read<const uint8_t*>(aManager, kMgrTiers);
    const auto tierCount = Read<uint32_t>(aManager, kMgrTierCount);
    Log(Fmt("pool %s: screen %.0fx%.0f, %u tiers, %u textures", aWhen, Read<float>(aManager, kMgrScreenW),
            Read<float>(aManager, kMgrScreenH), tierCount, Read<uint32_t>(aManager, kMgrTextureCount)));
    for (uint32_t i = 0; i < tierCount && i < kTiers; ++i)
    {
        const uint8_t* tier = tiers + i * kTierStride;
        Log(Fmt("  tier %u: %u x %.0f px, wanted above coverage %.4f", i, Read<uint32_t>(tier, kTierCount),
                Read<float>(tier, kTierSize), Read<float>(tier, kTierLower)));
    }
}
// Diagnostics: the width over height of a node ad's mesh box (world box, so a turned board reads narrower); 0 for a
// component wrapper, a node that is gone or a flat box. The box holds the whole mesh, a frame or pole included.
double BoardBoxAspect(const void* aWrapper)
{
    // Only a node wrapper holds a node instance at +0x10; a component wrapper holds another object there.
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!aWrapper || Read<uintptr_t>(aWrapper, 0) != base + kNodeWrapperVtableRvaEarly)
    {
        return 0;
    }
    const auto block = Read<const uint32_t*>(aWrapper, kWrapperNodeRef);
    auto* node = Read<void*>(aWrapper, kWrapperNode);
    if (!node || !block || *block == 0)
    {
        return 0;
    }
    alignas(16) float box[8] = {};
    NodeMeshBox(node, box);
    const double w = (std::max)(std::fabs(box[4] - box[0]), std::fabs(box[5] - box[1]));
    const double h = std::fabs(box[6] - box[2]);
    return w <= 0.01 || h <= 0.01 ? 0 : w / h;
}

// Diagnostics: the format the board's world::AdvertisementNode declares (node +0x6C, AdvertisementFormat), reached
// through the node instance's THandle<world::Node> at +0x60, the path TrySetRandomContentFromTweak takes; -1 when
// unreadable. The handle is strong, so the node lives as long as the node instance.
constexpr size_t kNodeInstanceNodeHandle = 0x60;
constexpr size_t kAdNodeFormat = 0x6C;
int BoardFormat(const void* aWrapper)
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!aWrapper || Read<uintptr_t>(aWrapper, 0) != base + kNodeWrapperVtableRvaEarly)
    {
        return -1;
    }
    const auto block = Read<const uint32_t*>(aWrapper, kWrapperNodeRef);
    const auto* instance = Read<const uint8_t*>(aWrapper, kWrapperNode);
    if (!instance || !block || *block == 0)
    {
        return -1;
    }
    const auto* node = Read<const uint8_t*>(instance, kNodeInstanceNodeHandle);
    const auto* nodeRef = Read<const uint32_t*>(instance, kNodeInstanceNodeHandle + 8);
    if (!node || !nodeRef || *nodeRef == 0)
    {
        return -1;
    }
    const uint8_t format = Read<uint8_t>(node, kAdNodeFormat);
    return format < 64 ? format : -1;
}

// Width over height of an AdvertisementFormat named by its proportions (Format_0_7x1 to Format_21x9, values 0 to 14);
// 0 for the vending machine letters and anything past them.
double FormatAspect(int aFormat)
{
    static const double kFormatAspects[15] = {0.7,       1.0,        1.0 / 0.7, 1.0 / 1.5, 0.5,
                                              1.0 / 3.3, 1.5,        2.0,       3.3,       0.75,
                                              4.0 / 3,   9.0 / 16,   9.0 / 21,  16.0 / 9,  21.0 / 9};
    return aFormat >= 0 && aFormat < 15 ? kFormatAspects[aFormat] : 0;
}

// Diagnostics: a node ad's board shape, one of the 9 ad formats, picked by the aspect of the node's mesh box (width
// over height, nearest in log scale); -1 for a component wrapper, a node that is gone or a flat box.
int BoardShape(const void* aWrapper)
{
    static const double kAspects[9] = {4.0 / 3, 16.0 / 9, 21.0 / 9, 33.0 / 10, 1.0, 3.0 / 4, 9.0 / 16, 9.0 / 21, 10.0 / 33};
    const double aspect = BoardBoxAspect(aWrapper);
    if (aspect <= 0)
    {
        return -1;
    }
    const double a = std::log(aspect);
    int best = 0;
    for (int i = 1; i < 9; ++i)
    {
        if (std::fabs(std::log(kAspects[i]) - a) < std::fabs(std::log(kAspects[best]) - a))
        {
            best = i;
        }
    }
    return best;
}


std::string RedrawSummary(double aSeconds);
std::string LatencySummary();
void NoteLive(const void* aWrapper);
void NoteFallback(const void* aWrapper);
// Steps between an in-view ad's creation and its first bound picture: 0 created, 1 texture acquired, 2 queued for a
// redraw, 3 drawn.
void NoteSpawnStep(const void* aInstance, int aStep);
void MaybeSummary();
std::string TileSummary(const void* aManager);
void PoolBySize(const void* aManager, uint32_t aHeld[kTiers], uint32_t aFree[kTiers]);

std::string AdName(uint64_t aId);
uint64_t PlaceKey(const void* aWrapper);
// Boards already logged as running against their mesh box, by place, so each is logged once a session.
std::unordered_set<uint64_t> g_shapeSuspectsLogged;

// Live ad instances against the content they show: the ad each one's first wrapper was given, and the tier of the
// texture it holds. Distinct (ad, tier) pairs are the textures a pool keyed by content would need.
constexpr size_t kInstanceInViewEarly = 0x98;
std::string SharingSummary(void* aLayer, const uint8_t* aTextures, uint32_t aTextureCount)
{
    std::unordered_map<const void*, uint32_t> tierOf;
    for (uint32_t i = 0; aTextures && i < aTextureCount; ++i)
    {
        tierOf[Read<const void*>(aTextures + i * kTexStride, kTexEntryTexture)] = Read<uint32_t>(aTextures + i * kTexStride, kTexTier);
    }
    struct Counts
    {
        uint32_t instances = 0, textured = 0, unknownAd = 0;
        std::unordered_set<uint64_t> ads, adTiers;
        std::unordered_map<uint64_t, uint32_t> perAd;
        // Boards one shared texture per (ad, shape, size) would serve, by size: textured instances and distinct keys.
        uint32_t texturedBySize[8] = {}, shapeUnknown = 0;
        std::set<std::tuple<uint64_t, int, uint32_t>> keys;
        uint32_t keysBySize[8] = {};
    } all, inView;
    uint32_t boardsLive = 0, boardsInView = 0, mixed = 0, maxWrappers = 0, formatIds = 0, otherIds = 0;
    uint32_t boardsFormatRead = 0, boardsAgainstMesh = 0, instancesMixedOrient = 0;
    std::string suspects;
    const auto* live = Read<const uint8_t*>(aLayer, kLayerInstancesEarly);
    const uint32_t liveCount = Read<uint32_t>(aLayer, kLayerInstanceCount);
    std::unordered_set<uint64_t> idsSeen;
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        for (uint32_t k = 0; live && k < liveCount && k < 4096; ++k)
        {
            const auto* instance = Read<const uint8_t*>(live + k * 0x10, 0);
            if (!instance)
            {
                continue;
            }
            const auto* list = Read<const uint8_t*>(instance, kInstanceWrappersEarly);
            const uint32_t count = Read<uint32_t>(instance, kInstanceWrapperCountEarly);
            maxWrappers = (std::max)(maxWrappers, count);
            boardsLive += count;
            if (Read<uint32_t>(instance, kInstanceInViewEarly) != 0)
            {
                boardsInView += count;
            }
            // Format against mesh: a board whose declared format runs the other way from its mesh box, and an instance
            // whose boards declare formats of both orientations (one texture, one layout, for both).
            int formatOrient = 0;
            bool mixedOrient = false;
            for (uint32_t i = 0; list && i < count && i < 64; ++i)
            {
                const void* wrapper = Read<const void*>(list + i * 0x10, 0);
                const int format = BoardFormat(wrapper);
                const double formatAspect = FormatAspect(format);
                if (formatAspect <= 0)
                {
                    continue;
                }
                ++boardsFormatRead;
                const int orient = formatAspect >= 1.3 ? 1 : formatAspect <= 0.77 ? -1 : 0;
                if (orient != 0 && formatOrient != 0 && orient != formatOrient)
                {
                    mixedOrient = true;
                }
                if (orient != 0)
                {
                    formatOrient = orient;
                }
                const double boxAspect = BoardBoxAspect(wrapper);
                const int boxOrient = boxAspect >= 1.3 ? 1 : boxAspect > 0 && boxAspect <= 0.77 ? -1 : 0;
                if (orient == 0 || boxOrient == 0 || orient == boxOrient)
                {
                    continue;
                }
                ++boardsAgainstMesh;
                const uint64_t place = PlaceKey(wrapper);
                if (place && g_shapeSuspectsLogged.insert(place).second && g_shapeSuspectsLogged.size() <= 200)
                {
                    const auto* node = Read<const uint8_t*>(wrapper, kWrapperNode);
                    auto shown = g_slotAds.find(wrapper);
                    suspects += Fmt("\n  format against mesh: board at (%.1f, %.1f, %.1f), format %d (%.2f wide per high), mesh "
                                    "box %.2f, ad %s, %s",
                                    Read<float>(node, kNodePosition), Read<float>(node, kNodePosition + 4),
                                    Read<float>(node, kNodePosition + 8), format, formatAspect, boxAspect,
                                    shown != g_slotAds.end() && shown->second.ad ? AdName(shown->second.ad).c_str() : "unknown",
                                    Read<uint32_t>(instance, kInstanceInViewEarly) != 0 ? "in view" : "out of view");
                }
            }
            if (mixedOrient)
            {
                ++instancesMixedOrient;
            }
            uint64_t ad = 0;
            int shape = -1;
            for (uint32_t i = 0; list && i < count && i < 64; ++i)
            {
                if (shape < 0)
                {
                    shape = BoardShape(Read<const void*>(list + i * 0x10, 0));
                }
                auto it = g_slotAds.find(Read<const void*>(list + i * 0x10, 0));
                if (it == g_slotAds.end() || !it->second.ad)
                {
                    continue;
                }
                if (ad && it->second.ad != ad)
                {
                    ++mixed;
                    break;
                }
                ad = it->second.ad;
            }
            const void* texture = Read<const void*>(instance, kRequesterTexture);
            const auto tier = texture && tierOf.count(texture) ? tierOf[texture] : 8u;
            const bool seen = Read<uint32_t>(instance, kInstanceInViewEarly) != 0;
            for (Counts* c : {&all, seen ? &inView : nullptr})
            {
                if (!c)
                {
                    continue;
                }
                ++c->instances;
                if (!ad)
                {
                    ++c->unknownAd;
                    continue;
                }
                if (tier < 8)
                {
                    ++c->textured;
                    c->ads.insert(ad);
                    c->adTiers.insert(ad * 8 + tier);
                    ++c->perAd[ad];
                    ++c->texturedBySize[tier];
                    if (shape < 0)
                    {
                        ++c->shapeUnknown;
                    }
                    else if (c->keys.insert({ad, shape, tier}).second)
                    {
                        ++c->keysBySize[tier];
                    }
                }
            }
            if (ad)
            {
                idsSeen.insert(ad);
            }
        }
    }
    auto* db = RED4ext::TweakDB::Get();
    for (uint64_t id : idsSeen)
    {
        RED4ext::CName library;
        if (db && db->TryGetValue(RED4ext::TweakDBID(RED4ext::TweakDBID(id), ".libraryName"), library) && !library.IsNone())
        {
            ++formatIds;
        }
        else
        {
            ++otherIds;
        }
    }
    auto line = [](const char* aName, const Counts& c) {
        uint32_t top = 0;
        for (const auto& [ad, n] : c.perAd)
        {
            top = (std::max)(top, n);
        }
        return Fmt("\n  sharing, %s: %u instances, %u with a texture, ad unknown %u; distinct ads %zu, distinct (ad, tier) %zu; "
                   "most instances on one ad %u",
                   aName, c.instances, c.textured, c.unknownAd, c.ads.size(), c.adTiers.size(), top) +
               Fmt("\n  sharing by (ad, shape from the box aspect, size), %s: %zu distinct for the boards of known shape (%u of unknown shape); "
                   "textured boards / distinct, 2048 to 32 px: %u/%u %u/%u %u/%u %u/%u %u/%u %u/%u %u/%u",
                   aName, c.keys.size(), c.shapeUnknown, c.texturedBySize[0], c.keysBySize[0], c.texturedBySize[1],
                   c.keysBySize[1], c.texturedBySize[2], c.keysBySize[2], c.texturedBySize[3], c.keysBySize[3],
                   c.texturedBySize[4], c.keysBySize[4], c.texturedBySize[5], c.keysBySize[5], c.texturedBySize[6],
                   c.keysBySize[6]);
    };
    size_t seen = 0, window = 0, localSeen = 0, localWindow = 0;
    {
        std::lock_guard<std::mutex> lock(g_boardMutex);
        seen = g_boardsSeen.size();
        window = g_boardsWindow.size();
        localSeen = g_localBoardsSeen.size();
        localWindow = g_localBoardsWindow.size();
        g_boardsWindow.clear();
        g_localBoardsWindow.clear();
    }
    return Fmt("\n  boards: seen this session %zu by place (+%zu entity-local, by object), this window %zu (+%zu); on live ads "
               "now %u, of them in view %u; wrapper kind unknown %u",
               seen, localSeen, window, localWindow, boardsLive, boardsInView, g_boardsUnknownKind.exchange(0)) +
           line("live", all) + line("in view", inView) +
           Fmt("\n  sharing: wrappers per instance max %u, instances whose wrappers show different ads %u; ad ids that are "
               "format records %u, other %u",
               maxWrappers, mixed, formatIds, otherIds) +
           Fmt("; boards that loaded with another copy's ad %u, given their own pick %u", g_inheritedAds.exchange(0),
               g_inheritedCleared.exchange(0)) +
           Fmt("; board definitions the game sets to one ad %u (in an ad list %u, of them for a venue, district or company %u), switched to a pick %u", g_setAds.exchange(0),
               g_setAdsListed.exchange(0), g_setAdsKept.exchange(0), g_setAdsReplaced.exchange(0)) +
           Fmt("\n  board shape: format read on %u live boards, format and mesh box run opposite ways on %u (places logged "
               "this session %zu); instances whose boards declare both orientations %u",
               boardsFormatRead, boardsAgainstMesh, g_shapeSuspectsLogged.size(), instancesMixedOrient) +
           suspects;
}

void LockManager(void* aManager)
{
    auto* spin = reinterpret_cast<volatile char*>(static_cast<uint8_t*>(aManager) + kMgrLock);
    while (_InterlockedCompareExchange8(spin, static_cast<char>(0xFF), 0) != 0)
    {
        YieldProcessor();
    }
}

void UnlockManager(void* aManager)
{
    _InterlockedExchange8(reinterpret_cast<volatile char*>(static_cast<uint8_t*>(aManager) + kMgrLock), 0);
}

// Every texture below 2048 px is a rectangle in one shared page, so the DynamicTexture pointer a requester holds is the
// same for all of them. The manager's binding list says which entry each requester holds: +0x38 an array of 16-byte
// handles (count +0x44); each binding holds the entry index at +0x0, a second index at +0x4 (-1 when none) and the
// requester's weak handle at +0x18 / +0x20 (read by 0x1406ffbf0; ReleaseTexture frees both indices).
constexpr size_t kMgrBindings = 0x38;
constexpr size_t kMgrBindingCount = 0x44;
constexpr size_t kBindIndex = 0x00;
constexpr size_t kBindSecondIndex = 0x04;
constexpr size_t kBindRequester = 0x18;
constexpr size_t kBindRequesterRef = 0x20;
// DTRequester::ApplyTexture (0x1406ffc6c) copies the entry's rectangle in the page to the requester's +0x18.
constexpr size_t kRequesterRect = 0x18;

struct Binding
{
    const void* requester;
    bool alive;
    int32_t index;
    int32_t second;
};

// Call with the manager's lock held.
std::vector<Binding> ReadBindings(const void* aManager)
{
    std::vector<Binding> out;
    const auto* list = Read<const uint8_t*>(aManager, kMgrBindings);
    const uint32_t count = Read<uint32_t>(aManager, kMgrBindingCount);
    if (!list || count > 8192)
    {
        return out;
    }
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto* binding = Read<const uint8_t*>(list, i * 16);
        if (!binding)
        {
            continue;
        }
        const auto* block = Read<const uint32_t*>(binding, kBindRequesterRef);
        out.push_back({Read<const void*>(binding, kBindRequester), block && *block > 0,
                       Read<int32_t>(binding, kBindIndex), Read<int32_t>(binding, kBindSecondIndex)});
    }
    return out;
}

// The entry index a requester holds now, or -1. Call with the manager's lock held.
int32_t HeldIndex(const void* aManager, const void* aRequester)
{
    const auto* list = Read<const uint8_t*>(aManager, kMgrBindings);
    const uint32_t count = Read<uint32_t>(aManager, kMgrBindingCount);
    for (uint32_t i = 0; list && i < count && count <= 8192; ++i)
    {
        const auto* binding = Read<const uint8_t*>(list, i * 16);
        if (binding && Read<const void*>(binding, kBindRequester) == aRequester)
        {
            return Read<int32_t>(binding, kBindIndex);
        }
    }
    return -1;
}

// What a requester's meshes show: the texture object and the rectangle in it.
uint64_t ShownKey(const void* aRequester)
{
    const uint64_t texture = reinterpret_cast<uint64_t>(Read<const void*>(aRequester, kRequesterTexture));
    const uint64_t a = Read<uint64_t>(aRequester, kRequesterRect);
    const uint64_t b = Read<uint64_t>(aRequester, kRequesterRect + 8);
    return texture ^ (a * 0x9E3779B97F4A7C15ull) ^ (b * 0xC2B2AE3D27D4EB4Full + (b >> 29));
}

// The same key for a texture entry: its texture object and its rectangle, the bytes ApplyTexture copies to a requester.
uint64_t EntryKey(const uint8_t* aEntry)
{
    const uint64_t texture = reinterpret_cast<uint64_t>(Read<const void*>(aEntry, kTexObject));
    const uint64_t a = Read<uint64_t>(aEntry, kTexRect);
    const uint64_t b = Read<uint64_t>(aEntry, kTexRect + 8);
    return texture ^ (a * 0x9E3779B97F4A7C15ull) ^ (b * 0xC2B2AE3D27D4EB4Full + (b >> 29));
}

bool InstancePosition(const uint8_t* aInstance, float* aOut);

// Who holds the textures in use, from the manager's binding list, refreshed every 120 ad-layer frames outside the pick
// (the summary can run inside a pick, where the manager's lock may be held).
std::mutex g_holderMutex;
std::string g_holderText;
// Boards logged showing a region they do not hold, by rounded position: once per place per session.
std::unordered_set<uint64_t> g_wrongRegionLogged;

void UpdateHolderText(void* aManager)
{
    Cost cost(kCostHolderText);
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const uint32_t textureCount = Read<uint32_t>(aManager, kMgrTextureCount);
    if (!textures || textureCount == 0 || textureCount > 4096)
    {
        return;
    }
    LockManager(aManager);
    const std::vector<Binding> bindings = ReadBindings(aManager);
    const uint32_t freeCount = Read<uint32_t>(aManager, kMgrFreeCount);
    // The free list against the entries: an index out of range, listed twice, or also held by a binding.
    uint32_t freeBad = 0, freeTwice = 0, freeHeld = 0;
    {
        const auto* freeList = Read<const uint32_t*>(aManager, kMgrFree);
        std::vector<uint8_t> state(textureCount, 0);
        for (const auto& binding : bindings)
        {
            for (int32_t index : {binding.index, binding.second})
            {
                if (index >= 0 && static_cast<uint32_t>(index) < textureCount)
                {
                    state[index] |= 2;
                }
            }
        }
        for (uint32_t i = 0; freeList && i < freeCount && freeCount <= 8192; ++i)
        {
            const uint32_t index = freeList[i];
            if (index >= textureCount)
            {
                ++freeBad;
                continue;
            }
            freeTwice += (state[index] & 1) ? 1 : 0;
            freeHeld += (state[index] & 2) ? 1 : 0;
            state[index] |= 1;
        }
    }
    UnlockManager(aManager);
    std::unordered_set<const void*> liveAds, liveSigns;
    void* layers[2] = {g_adLayer.load(), g_signLayer.load()};
    for (int l = 0; l < 2; ++l)
    {
        const auto* live = layers[l] ? Read<const uint8_t*>(layers[l], kLayerInstancesEarly) : nullptr;
        const uint32_t liveCount = layers[l] ? Read<uint32_t>(layers[l], kLayerInstanceCount) : 0;
        for (uint32_t k = 0; live && k < liveCount; ++k)
        {
            if (const void* instance = Read<const void*>(live + k * 0x10, 0))
            {
                (l == 0 ? liveAds : liveSigns).insert(instance);
            }
        }
    }
    // What each live board's meshes show (the region recorded at its last bind) against who holds that region now. A
    // board showing a region another board holds shows that board's picture; one showing a region nobody holds shows
    // whatever is drawn there next.
    uint32_t heldTwice = 0, showsOther = 0, showsOtherInView = 0, showsFree = 0, showsFreeInView = 0,
             showsFreeNoTexture = 0, shownTwice = 0, waitingOnOwnDraw = 0;
    {
        std::unordered_map<int32_t, uint32_t> byIndex;
        for (const auto& binding : bindings)
        {
            for (int32_t index : {binding.index, binding.second})
            {
                if (binding.alive && index >= 0)
                {
                    ++byIndex[index];
                }
            }
        }
        for (const auto& [index, n] : byIndex)
        {
            heldTwice += n > 1 ? n - 1 : 0;
        }
        std::unordered_map<uint64_t, const void*> holderOf;
        std::unordered_map<const void*, uint64_t> own;
        for (const auto* set : {&liveAds, &liveSigns})
        {
            for (const void* instance : *set)
            {
                const uint64_t key = Read<const void*>(instance, kRequesterTexture) ? ShownKey(instance) : 0;
                own[instance] = key;
                if (key)
                {
                    holderOf.emplace(key, instance);
                }
            }
        }
        std::vector<std::pair<const void*, uint64_t>> shown;
        std::unordered_set<const void*> pending;
        std::unordered_set<uint64_t> heldBack;
        {
            std::lock_guard<std::mutex> lock(g_bindMutex);
            for (const auto& [instance, key] : g_boundTexture)
            {
                if (key && own.count(instance))
                {
                    shown.emplace_back(instance, key);
                }
            }
            for (const auto& [instance, refresh] : g_pendingBind)
            {
                pending.insert(instance);
            }
            for (const auto& heldTexture : g_heldTextures)
            {
                const auto* entries = Read<const uint8_t*>(heldTexture.manager, kMgrTextures);
                if (entries && heldTexture.index < textureCount)
                {
                    heldBack.insert(EntryKey(entries + heldTexture.index * kTexStride));
                }
            }
        }
        std::unordered_map<uint64_t, uint32_t> shownCount;
        for (const auto& [instance, key] : shown)
        {
            ++shownCount[key];
        }
        for (const auto& [key, n] : shownCount)
        {
            shownTwice += n > 1 ? n - 1 : 0;
        }
        for (const auto& [instance, key] : shown)
        {
            const uint64_t mine = own[instance];
            if (key == mine)
            {
                continue;
            }
            if (pending.count(instance) && heldBack.count(key))
            {
                ++waitingOnOwnDraw; // DrawBeforeShow: the old picture stays until the new texture is drawn
                continue;
            }
            const auto* inst = static_cast<const uint8_t*>(instance);
            const bool inView = Read<uint32_t>(inst, kInstanceInViewEarly) != 0;
            const auto other = holderOf.find(key);
            const bool byOther = other != holderOf.end() && other->second != instance;
            if (byOther)
            {
                ++showsOther;
                showsOtherInView += inView ? 1 : 0;
            }
            else if (!heldBack.count(key))
            {
                ++showsFree;
                showsFreeInView += inView ? 1 : 0;
                showsFreeNoTexture += mine == 0 ? 1 : 0;
            }
            else
            {
                continue;
            }
            float p[3] = {};
            if (!InstancePosition(inst, p))
            {
                continue;
            }
            const uint64_t place = (static_cast<uint64_t>(static_cast<int64_t>(p[0] * 2.0f) & 0x1FFFFF) << 42) |
                                   (static_cast<uint64_t>(static_cast<int64_t>(p[1] * 2.0f) & 0x1FFFFF) << 21) |
                                   (static_cast<uint64_t>(static_cast<int64_t>(p[2] * 2.0f) & 0x1FFFFF));
            if (g_wrongRegionLogged.size() < 4096 && g_wrongRegionLogged.insert(place).second)
            {
                float q[3] = {};
                const bool otherPos = byOther && InstancePosition(static_cast<const uint8_t*>(other->second), q);
                Log(Fmt("wrong picture: board at (%.1f, %.1f, %.1f), %s, shows a region %s%s; it holds %s%s", p[0], p[1],
                        p[2], inView ? "in view" : "out of view",
                        byOther ? "another board holds now" : "no board holds (back in the pool)",
                        otherPos ? Fmt(", that board at (%.1f, %.1f, %.1f)", q[0], q[1], q[2]).c_str() : "",
                        mine ? "a texture of its own" : "no texture", pending.count(instance) ? ", its bind waiting" : ""));
            }
        }
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uint32_t held = 0, second = 0, byAd = 0, bySign = 0, byScreen = 0, deadRequester = 0, adNotLive = 0, other = 0,
             empty = 0;
    uint32_t secondInView = 0, secondOutOfView = 0;
    std::unordered_map<uintptr_t, uint32_t> others;
    for (const auto& binding : bindings)
    {
        const uint32_t n = (binding.index >= 0 ? 1u : 0u) + (binding.second >= 0 ? 1u : 0u);
        held += binding.index >= 0 ? 1 : 0;
        second += binding.second >= 0 ? 1 : 0;
        if (n == 0)
        {
            ++empty;
        }
        else if (!binding.alive)
        {
            deadRequester += n;
        }
        else if (liveAds.count(binding.requester))
        {
            byAd += n;
            if (binding.second >= 0)
            {
                ++(Read<uint32_t>(binding.requester, kInstanceInViewEarly) != 0 ? secondInView : secondOutOfView);
            }
        }
        else if (liveSigns.count(binding.requester))
        {
            bySign += n;
        }
        else if (IsAdInstanceVtable(Read<uintptr_t>(binding.requester, 0)))
        {
            adNotLive += n;
        }
        else if (IsScreenInstance(binding.requester))
        {
            byScreen += n;
        }
        else
        {
            other += n;
            ++others[Read<uintptr_t>(binding.requester, 0) - base];
        }
    }
    std::vector<std::pair<uint32_t, uintptr_t>> top;
    for (const auto& [rva, n] : others)
    {
        top.emplace_back(n, rva);
    }
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string list;
    for (size_t i = 0; i < top.size() && i < 6; ++i)
    {
        list += Fmt("%s0x%llx %u", i ? ", " : "", static_cast<unsigned long long>(top[i].second), top[i].first);
    }
    std::string text = Fmt("\n  free list: %u entries out of range, %u listed twice, %u also held by a binding", freeBad,
                           freeTwice, freeHeld);
    text += Fmt("\n  texture holders: %u entries, %u free, %u in bindings (%u as a second texture), %u held back "
                           "for a draw; held by live ads %u, live signs %u, screens %u, ad instances no longer live %u, "
                           "requesters gone %u, others %u (vtable rva and requesters: %s); empty bindings %u; second textures on "
                           "ads in view %u, out of view %u; dropped from out-of-view ads %u",
                           textureCount, freeCount, held + second, second, HeldBackCount(),
                           byAd, bySign, byScreen, adNotLive, deadRequester, other, list.empty() ? "none" : list.c_str(), empty,
                           secondInView, secondOutOfView, g_secondsDropped.exchange(0));
    text += Fmt("\n  what boards show: textures held by two boards %u; boards showing a region another board holds %u "
                "(%u in view), a region no board holds %u (%u in view, %u holding no texture now); regions shown on "
                "two boards %u; boards keeping their old picture until their draw %u",
                heldTwice, showsOther, showsOtherInView, showsFree, showsFreeInView, showsFreeNoTexture, shownTwice,
                waitingOnOwnDraw);
    std::lock_guard<std::mutex> lock(g_holderMutex);
    g_holderText = text;
}

uint32_t TexTier(const uint8_t* aTextures, uint32_t aIndex);
bool InstancePosition(const uint8_t* aInstance, float* aOut);

void PublishLiveStats(void* aManager, void* aLayer);
std::string LowestSpace();

// Every kQualityEvery ad-layer frames: each in-view ad's held size against its wanted size, as ad-seconds.
ULONGLONG g_lastQualitySample = 0;
void SampleQuality(void* aManager, void* aLayer)
{
    Cost cost(kCostQualitySample);
    const ULONGLONG now = GetTickCount64();
    const double dt = g_lastQualitySample && now - g_lastQualitySample < 5000 ? (now - g_lastQualitySample) / 1000.0 : 0.0;
    g_lastQualitySample = now;
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const uint32_t textureCount = Read<uint32_t>(aManager, kMgrTextureCount);
    const auto* entries = Read<const uint8_t*>(aLayer, kLayerInstancesEarly);
    const uint32_t live = Read<uint32_t>(aLayer, kLayerInstanceCount);
    if (!textures || !entries || dt <= 0)
    {
        return;
    }
    std::unordered_map<const void*, int32_t> held;
    // What each live requester's texture looks like to a mesh, to find meshes that show a texture someone else holds.
    std::unordered_map<uint64_t, const void*> keyOwner;
    LockManager(aManager);
    std::string screens;
    uint32_t screenCount = 0, screenInView = 0, screenNone = 0, screenSmall = 0;
    double scOk = 0, scOne = 0, scTwo = 0, scNone = 0;
    for (const auto& binding : ReadBindings(aManager))
    {
        if (binding.alive && IsScreenInstance(binding.requester))
        {
            ++screenCount;
            const float coverage = Read<float>(binding.requester, kReqCoverage);
            const bool inView = Read<uint32_t>(binding.requester, kInstanceInViewEarly) != 0;
            screenInView += inView ? 1 : 0;
            const uint32_t wanted = WantedTier(aManager, binding.requester);
            const bool none = binding.index < 0 || static_cast<uint32_t>(binding.index) >= textureCount;
            const uint32_t got = none ? kTiers : TexTier(textures, static_cast<uint32_t>(binding.index));
            screenNone += none ? 1 : 0;
            screenSmall += !none && got > wanted ? 1 : 0;
            if (inView)
            {
                (none ? scNone : got <= wanted ? scOk : got - wanted >= 2 ? scTwo : scOne) += dt;
            }
            if (screenCount <= 6)
            {
                std::string pickText = ", never picked";
                {
                    std::lock_guard<std::mutex> pickLock(g_screenPickMutex);
                    if (g_screenLayoutLogged.size() < 40 && g_screenLayoutLogged.insert(binding.requester).second)
                    {
                        Log(Fmt("screen: %p at %.3f%%, ", binding.requester, coverage) + ScreenOwnerText(binding.requester));
                    }
                    auto it = g_screenPicks.find(binding.requester);
                    if (it != g_screenPicks.end())
                    {
                        const ScreenPick& sp = it->second;
                        pickText = Fmt(", %u picks this window, last %.1f s ago (%s, wanted %u px, %s)",
                                       sp.calls, (now - sp.at) / 1000.0, PickLimitText(sp.maxTier).c_str(),
                                       kTopSize >> sp.wanted,
                                       sp.blocked ? "refused by the plugin"
                                       : sp.got < 0 ? "no texture"
                                                    : Fmt("got %u px", kTopSize >> sp.got).c_str());
                        it->second.calls = 0;
                    }
                }
                screens += Fmt("%s%.3f%%%s wants %u px, holds %s%s", screenCount > 1 ? "; " : "", coverage, inView ? " in view" : "",
                               kTopSize >> wanted, none ? "none" : Fmt("%u px", kTopSize >> got).c_str(), pickText.c_str());
            }
        }
        held[binding.requester] = binding.index;
        if (binding.alive && binding.index >= 0 && Read<const void*>(binding.requester, kRequesterTexture))
        {
            keyOwner[ShownKey(binding.requester)] = binding.requester;
        }
    }
    UnlockManager(aManager);
    {
        uint32_t wrong[2] = {};
        void* layers[2] = {aLayer, g_signLayer.load()};
        std::lock_guard<std::mutex> bindLock(g_bindMutex);
        for (int l = 0; l < 2; ++l)
        {
            const auto* list = layers[l] ? Read<const uint8_t*>(layers[l], kLayerInstancesEarly) : nullptr;
            const uint32_t count = layers[l] ? Read<uint32_t>(layers[l], kLayerInstanceCount) : 0;
            for (uint32_t i = 0; list && i < count; ++i)
            {
                const auto* instance = Read<const uint8_t*>(list, i * 0x10);
                if (!instance || Read<uint32_t>(instance, kInstanceInViewEarly) == 0)
                {
                    continue;
                }
                auto bound = g_boundTexture.find(instance);
                if (bound == g_boundTexture.end() || bound->second == 0)
                {
                    continue;
                }
                auto owner = keyOwner.find(bound->second);
                wrong[l] += owner != keyOwner.end() && owner->second != instance ? 1 : 0;
            }
        }
        std::lock_guard<std::mutex> lock(g_seenMutex);
        g_wrongPictureAds += wrong[0];
        g_wrongPictureSigns += wrong[1];
    }
    double one = 0, two = 0, fallback = 0, ok = 0;
    struct Worst
    {
        uint32_t gap, wanted, got;
        const uint8_t* instance;
    };
    std::vector<Worst> worst;
    std::vector<const uint8_t*> small;
    // Animated ads in view: the instance's AnimatedAdvertController (weak handle +0x190 / +0x198) pauses at its next marker
    // while its flag +0x88 is set, which the instance's update does in view below 8% coverage (0x14249e33e).
    uint32_t animatedInView = 0, animatedPaused = 0, animatedPausedSmall = 0;
    std::vector<float> pausedCoverage;
    // Pool demand: every live ad by the size it wanted when last in view, and by the size it holds.
    uint32_t lastWanted[kTiers + 1] = {}, holding[kTiers + 1] = {};
    for (uint32_t i = 0; i < live; ++i)
    {
        const auto* instance = Read<const uint8_t*>(entries, i * 0x10);
        if (!instance || !IsAdInstanceVtable(Read<uintptr_t>(instance, 0)))
        {
            continue;
        }
        {
            auto h = held.find(instance);
            ++holding[h == held.end() || h->second < 0 || static_cast<uint32_t>(h->second) >= textureCount
                          ? kTiers
                          : (std::min)(TexTier(textures, static_cast<uint32_t>(h->second)), kLowestTier)];
            const bool inView = Read<uint32_t>(instance, kInstanceInViewEarly) != 0;
            if (inView)
            {
                if (g_lastWanted.size() > 16384)
                {
                    g_lastWanted.clear();
                }
                g_lastWanted[instance] = static_cast<uint8_t>(WantedTier(aManager, instance));
            }
            auto w = g_lastWanted.find(instance);
            ++lastWanted[w == g_lastWanted.end() ? kTiers : (std::min)(static_cast<uint32_t>(w->second), kLowestTier)];
            if (!inView)
            {
                continue;
            }
            const auto* block = Read<const uint32_t*>(instance, 0x198);
            if (const auto* controller = Read<const uint8_t*>(instance, 0x190); controller && block && *block > 0)
            {
                ++animatedInView;
                if (Read<uint8_t>(controller, 0x88) != 0)
                {
                    ++animatedPaused;
                    const float coverage = Read<float>(instance, kReqCoverage);
                    animatedPausedSmall += coverage < (g_animateAbove ? *g_animateAbove : 8.0f) ? 1 : 0;
                    pausedCoverage.push_back(coverage);
                }
            }
        }
        auto it = held.find(instance);
        if (it == held.end() || it->second < 0 || static_cast<uint32_t>(it->second) >= textureCount)
        {
            fallback += dt;
            continue;
        }
        const uint32_t got = TexTier(textures, static_cast<uint32_t>(it->second));
        const uint32_t wanted = WantedTier(aManager, instance);
        if (got <= wanted)
        {
            ok += dt;
        }
        else
        {
            (got - wanted >= 2 ? two : one) += dt;
            worst.push_back({got - wanted, wanted, got, instance});
            if (got - wanted >= 2)
            {
                small.push_back(instance);
            }
        }
    }
    {
        double sOk = 0, sOne = 0, sTwo = 0, sNone = 0;
        std::vector<float> coverages;
        struct SignWorst
        {
            uint32_t gap, wanted, got;
            float coverage;
        };
        std::vector<SignWorst> signWorst;
        void* signs = g_signLayer.load();
        const auto* signEntries = signs ? Read<const uint8_t*>(signs, kLayerInstancesEarly) : nullptr;
        const uint32_t signLive = signs ? Read<uint32_t>(signs, kLayerInstanceCount) : 0;
        for (uint32_t i = 0; signEntries && i < signLive; ++i)
        {
            const auto* instance = Read<const uint8_t*>(signEntries, i * 0x10);
            if (!instance || !IsSignInstance(instance) || Read<uint32_t>(instance, kInstanceInViewEarly) == 0)
            {
                continue;
            }
            const float coverage = Read<float>(instance, kReqCoverage);
            coverages.push_back(coverage);
            const uint32_t wanted = WantedTier(aManager, instance);
            auto it = held.find(instance);
            if (it == held.end() || it->second < 0 || static_cast<uint32_t>(it->second) >= textureCount)
            {
                sNone += dt;
                signWorst.push_back({kTiers, wanted, kTiers, coverage});
                continue;
            }
            const uint32_t got = TexTier(textures, static_cast<uint32_t>(it->second));
            if (got <= wanted)
            {
                sOk += dt;
            }
            else
            {
                (got - wanted >= 2 ? sTwo : sOne) += dt;
                signWorst.push_back({got - wanted, wanted, got, coverage});
            }
        }
        std::sort(coverages.begin(), coverages.end());
        std::sort(signWorst.begin(), signWorst.end(), [](const SignWorst& a, const SignWorst& b) { return a.gap > b.gap; });
        std::string signList;
        for (size_t i = 0; i < signWorst.size() && i < 3; ++i)
        {
            const SignWorst& s = signWorst[i];
            signList += Fmt("%s%.3f%% wants %u px, holds %s", i ? "; " : "", s.coverage, kTopSize >> s.wanted,
                            s.got >= kTiers ? "none" : Fmt("%u px", kTopSize >> s.got).c_str());
        }
        std::lock_guard<std::mutex> lock(g_seenMutex);
        g_screenOkSec += scOk;
        g_screenOneSec += scOne;
        g_screenTwoSec += scTwo;
        g_screenNoneSec += scNone;
        g_screenNow = Fmt("%u with a binding, %u in view, %u with no texture, %u smaller than wanted%s%s", screenCount,
                          screenInView, screenNone, screenSmall, screens.empty() ? "" : ": ", screens.c_str());
        g_signOkSec += sOk;
        g_signOneSec += sOne;
        g_signTwoSec += sTwo;
        g_signNoneSec += sNone;
        g_signNow = Fmt("%zu in view, coverage median %.3f%%, largest %.3f%%; worst: %s", coverages.size(),
                        coverages.empty() ? 0.0f : coverages[coverages.size() / 2],
                        coverages.empty() ? 0.0f : coverages.back(), signList.empty() ? "none small" : signList.c_str());
    }
    std::sort(worst.begin(), worst.end(), [](const Worst& a, const Worst& b) { return a.gap > b.gap; });
    std::string list;
    for (size_t i = 0, shown = 0; i < worst.size() && shown < 3; ++i)
    {
        float p[3];
        if (InstancePosition(worst[i].instance, p))
        {
            list += Fmt("%s(%.1f, %.1f, %.1f) wants %u px, holds %u px", shown ? "; " : "", p[0], p[1], p[2],
                        kTopSize >> worst[i].wanted, kTopSize >> worst[i].got);
            ++shown;
        }
    }
    uint32_t swapWaiting = 0, noPick = 0, refused = 0, refusedFreeAbove = 0, gotSmaller = 0, gotWanted = 0;
    std::string refusedLast;
    {
        std::lock_guard<std::mutex> lock(g_lastPickMutex);
        for (const auto* instance : small)
        {
            if (Read<const void*>(instance, kRequesterReplacement))
            {
                ++swapWaiting;
                continue;
            }
            auto it = g_lastPick.find(instance);
            if (it == g_lastPick.end() || now - it->second.at > 1000)
            {
                ++noPick;
                continue;
            }
            const LastPick& last = it->second;
            if (last.got == kTiers - 1)
            {
                ++refused;
                uint32_t above = 0;
                for (uint32_t t = 0; t <= last.maxTier && t < kTiers; ++t)
                {
                    above += last.freeTier[t];
                }
                refusedFreeAbove += above ? 1 : 0;
                refusedLast = Fmt("wanted %u, allowed up to %u, free:", last.wanted, last.maxTier);
                for (uint32_t t = 0; t < kTiers; ++t)
                {
                    if (last.freeTier[t])
                    {
                        refusedLast += Fmt(" t%u=%u", t, last.freeTier[t]);
                    }
                }
            }
            else
            {
                ++(last.got > last.wanted ? gotSmaller : gotWanted);
            }
        }
    }
    std::lock_guard<std::mutex> lock(g_seenMutex);
    {
        std::sort(pausedCoverage.begin(), pausedCoverage.end());
        g_animatedNow = Fmt("in view %u, paused %u (under AnimateAbove %.1f%% of the screen %u), paused coverage median "
                            "%.2f%%, largest %.2f%%",
                            animatedInView, animatedPaused, g_animateAbove ? *g_animateAbove : 8.0f, animatedPausedSmall,
                            pausedCoverage.empty() ? 0.0f : pausedCoverage[pausedCoverage.size() / 2],
                            pausedCoverage.empty() ? 0.0f : pausedCoverage.back());
    }
    {
        std::string demand = "wanted when last in view:";
        for (uint32_t t = 0; t <= kLowestTier; ++t)
        {
            demand += Fmt(" %u px %u,", kTopSize >> t, lastWanted[t]);
        }
        demand += Fmt(" never in view %u; holding:", lastWanted[kTiers]);
        for (uint32_t t = 0; t <= kLowestTier; ++t)
        {
            demand += Fmt(" %u px %u,", kTopSize >> t, holding[t]);
        }
        demand += Fmt(" none %u", holding[kTiers]);
        g_demandNow = demand;
    }
    g_smallSwapWaiting += swapWaiting;
    g_smallNoPick += noPick;
    g_smallRefused += refused;
    g_smallRefusedFreeAbove += refusedFreeAbove;
    g_smallGotSmaller += gotSmaller;
    g_smallGotWanted += gotWanted;
    if (!refusedLast.empty())
    {
        g_smallRefusedLast = refusedLast;
    }
    g_lowOneSec += one;
    g_lowTwoSec += two;
    g_fallbackSec += fallback;
    g_okSec += ok;
    ++g_qualitySamples;
    if (!worst.empty())
    {
        g_worstNow = Fmt("%zu small now, worst: %s", worst.size(), list.c_str());
    }
}

extern std::atomic<uint64_t> g_totalToFallback, g_totalGoneWithPicture;
extern uint32_t g_goneWithPicture, g_fallbackLines;
std::string SeenSummary()
{
    std::lock_guard<std::mutex> lock(g_seenMutex);
    const double total = g_lowOneSec + g_lowTwoSec + g_fallbackSec + g_okSec;
    auto pct = [&](double v) { return total > 0 ? 100.0 * v / total : 0.0; };
    std::vector<std::pair<uint32_t, const PictureStat*>> most;
    for (const auto& [instance, stat] : g_pictures)
    {
        most.emplace_back(stat.changes, &stat);
    }
    std::sort(most.begin(), most.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string top, histories;
    for (size_t i = 0, shown = 0; i < most.size() && shown < 3; ++i)
    {
        const PictureStat& stat = *most[i].second;
        if (most[i].first >= 3 && stat.hasPos)
        {
            const float* p = stat.pos;
            top += Fmt("%s(%.1f, %.1f, %.1f) %u", shown ? "; " : "", p[0], p[1], p[2], most[i].first);
            ++shown;
            if (shown <= 2)
            {
                histories += Fmt("\n    (%.1f, %.1f, %.1f): %s", p[0], p[1], p[2], stat.history.c_str());
            }
        }
    }
    std::string text = Fmt("\n  seen, quality (in-view ads, ad-seconds over %u samples): right size or larger %.0f (%.0f%%), one "
                           "size small %.0f (%.0f%%), two or more small %.0f (%.0f%%), on the fallback %.0f (%.0f%%); %s",
                           g_qualitySamples, g_okSec, pct(g_okSec), g_lowOneSec, pct(g_lowOneSec), g_lowTwoSec,
                           pct(g_lowTwoSec), g_fallbackSec, pct(g_fallbackSec),
                           g_worstNow.empty() ? "none small at the last sample" : g_worstNow.c_str());
    text += Fmt("\n  seen, picture changes on in-view ads: %u on %zu ads; ads changing 3 or more times in 2 s %u; went to "
                "the fallback while in view %u; seen on the fallback after giving their texture up %u; most changes: %s",
                g_pictureChanges, g_pictures.size(), g_flickerAds, g_toFallbackInView, g_lookBackOnFallback.exchange(0),
                top.empty() ? "none 3 or more" : top.c_str());
    if (!histories.empty())
    {
        text += "\n  seen, latest changes of the two that changed most (tenths of a second, + bigger - smaller = same size L from "
                "the fallback F to it, px shown / px wanted):" + histories;
    }
    text += Fmt("\n  seen, why two or more small (ads over the samples): swap waiting for its redraw %u, no pick in the last "
                "1 s %u, last pick refused %u (with a free texture the pick allowed %u; last: %s), last pick gave a smaller "
                "size %u, last pick gave the size wanted %u",
                g_smallSwapWaiting, g_smallNoPick, g_smallRefused, g_smallRefusedFreeAbove,
                g_smallRefusedLast.empty() ? "none" : g_smallRefusedLast.c_str(), g_smallGotSmaller, g_smallGotWanted);
    {
        auto split = [](double ok, double one, double two, double none) {
            const double total = ok + one + two + none;
            auto pct = [&](double v) { return total > 0 ? 100.0 * v / total : 0.0; };
            return total > 0 ? Fmt("%.0f%% / %.0f%% / %.0f%% / %.0f%% of %.0f s", pct(ok), pct(one), pct(two), pct(none), total)
                             : std::string("none in view");
        };
        text += Fmt("\n  seen, in view by kind (right size or larger / one size small / two or more small / no texture): "
                    "ads %s; signs %s; screens %s",
                    split(g_okSec, g_lowOneSec, g_lowTwoSec, g_fallbackSec).c_str(),
                    split(g_signOkSec, g_signOneSec, g_signTwoSec, g_signNoneSec).c_str(),
                    split(g_screenOkSec, g_screenOneSec, g_screenTwoSec, g_screenNoneSec).c_str());
        text += "\n  street signs at the last sample: " + (g_signNow.empty() ? std::string("none") : g_signNow);
        g_signOkSec = g_signOneSec = g_signTwoSec = g_signNoneSec = 0;
        g_screenOkSec = g_screenOneSec = g_screenTwoSec = g_screenNoneSec = 0;
        std::string picks;
        for (uint32_t c = 0; c < kClassCount; ++c)
        {
            picks += Fmt("%s%s %u / %u / %u / %u", c ? "; " : "", kClassNames[c], g_pickGot[c].exchange(0),
                         g_pickBlocked[c].exchange(0), g_pickNoTexture[c].exchange(0), g_pickDemand[c].exchange(0));
        }
        text += "\n  picks by kind (got a texture / refused by the plugin / no texture free / noted as demand): " + picks;
    }
    text += Fmt("\n  screens (world widgets) at the last sample: %s; refused picks this window %u, last wanted %u px",
                g_screenNow.empty() ? "none" : g_screenNow.c_str(), g_refusedScreen.exchange(0),
                kTopSize >> (std::min)(g_refusedScreenWanted.load(), kLowestTier));
    text += "\n  pool demand, live ads at the last sample: " + g_demandNow;
    text += "\n  animated ads at the last sample: " + g_animatedNow;
    text += Fmt("\n  seen, in view and showing a texture another requester holds (sightings over the samples): ads %u, "
                "street signs %u",
                g_wrongPictureAds, g_wrongPictureSigns);
    g_wrongPictureAds = g_wrongPictureSigns = 0;
    text += Fmt("\n  seen, picture changes by kind: bigger %u, smaller %u, same size %u, from the fallback %u, to the fallback "
                "%u, size unknown %u",
                g_changeBigger, g_changeSmaller, g_changeSameSize, g_changeFromFallback, g_toFallbackInView,
                g_changeSizeUnknown);
    g_smallSwapWaiting = g_smallNoPick = g_smallRefused = g_smallRefusedFreeAbove = g_smallGotSmaller = g_smallGotWanted = 0;
    g_smallRefusedLast.clear();
    g_changeBigger = g_changeSmaller = g_changeSameSize = g_changeFromFallback = g_changeSizeUnknown = 0;
    g_lowOneSec = g_lowTwoSec = g_fallbackSec = g_okSec = 0;
    g_qualitySamples = 0;
    g_worstNow.clear();
    g_pictures.clear();
    text += Fmt("\n  seen, in-view ads whose boards had unloaded when their picture was cleared (no board left to show a fallback): "
                "%u (session %llu); went to the fallback with a board still there: session %llu",
                g_goneWithPicture, static_cast<unsigned long long>(g_totalGoneWithPicture.load()),
                static_cast<unsigned long long>(g_totalToFallback.load()));
    g_goneWithPicture = g_fallbackLines = 0;
    g_pictureChanges = g_flickerAds = g_toFallbackInView = 0;
    return text;
}

std::string HolderSummary()
{
    std::lock_guard<std::mutex> lock(g_holderMutex);
    return g_holderText;
}

// Releases by pass and size, the look-back wait after a release, the out-of-view tick length, and the scarce-size scan.
std::string ScarceSummary()
{
    std::string text = "\n  given back by out-of-view instances, by size 2048/1024/512/256/128/64/32:";
    for (uint32_t p = 0; p < kPassCount; ++p)
    {
        text += Fmt("%s %s", p ? ";" : "", kPassNames[p]);
        for (uint32_t t = 0; t <= kLowestTier; ++t)
        {
            text += Fmt("%s%u", t ? "/" : " ", g_releasedBy[p][t].exchange(0));
        }
    }
    std::string waits;
    {
        std::lock_guard<std::mutex> lock(g_releasedMutex);
        for (uint32_t p = 0; p < kPassCount; ++p)
        {
            for (uint32_t s = 0; s < 2; ++s)
            {
                auto& v = g_lookBackMs[p][s];
                if (v.empty())
                {
                    continue;
                }
                std::sort(v.begin(), v.end());
                waits += Fmt("%s%s %s: %zu, median %u ms, 90%% %u ms, max %u ms", waits.empty() ? "" : "; ", kPassNames[p],
                             s == 0 ? "2048/1024 px" : "smaller", v.size(), v[v.size() / 2], v[v.size() * 9 / 10], v.back());
                v.clear();
            }
        }
        text += Fmt("\n  look-back after a release (in view until its own picture shows): %s; still waiting %zu; gave up "
                    "after %llu ms %u; turned away first %u; left the layer before coming back %u",
                    waits.empty() ? "none" : waits.c_str(), g_released.size(), kLookBackGiveUpMs, g_lookBackGaveUp.exchange(0),
                    g_lookBackTurnedAway.exchange(0), g_releasedGone.exchange(0));
    }
    const float msPerTick = g_msPerTick.load();
    text += msPerTick > 0.0f
                ? Fmt("\n  out-of-view delay: %u ticks, a tick lasts %.1f ms, so about %.0f ms", kOutOfViewTicks, msPerTick,
                      msPerTick * kOutOfViewTicks)
                : Fmt("\n  out-of-view delay: %u ticks, tick length not measured yet", kOutOfViewTicks);
    const char* holderNames[kHoldKinds] = {"ads in view",    "ads out of view under the delay", "past it",
                                           "screens in view", "screens out of view",            "signs",
                                           "other"};
    text += Fmt("\n  free-size check before a pick: %u calls; said free where the game's index test said none %u, "
                "said none where it said free %u",
                g_tierFreeCalls.exchange(0), g_tierFreeNowYes.exchange(0), g_tierFreeNowNo.exchange(0));
    {
        std::lock_guard<std::mutex> lock(g_vehicleCapMutex);
        text += Fmt("\n  vehicle screens held to 1024 px: %zu", g_vehicleScreensCapped.size());
        g_vehicleScreensCapped.clear();
    }
    text += Fmt("\n  scarce sizes: %u scans", g_scarceScans.exchange(0));
    for (uint32_t s = 0; s < kScarceTiers; ++s)
    {
        text += Fmt("; %u px: in-view wants with none free ads %u, signs %u, screens %u, other %u; given back %u; nothing "
                    "past the delay to give %u; held by",
                    kTopSize >> s, g_scarceWant[s][kClassAd].exchange(0), g_scarceWant[s][kClassSign].exchange(0),
                    g_scarceWant[s][kClassScreen].exchange(0), g_scarceWant[s][kClassOther].exchange(0),
                    g_scarceReleased[s].exchange(0), g_scarceNoneToGive[s].exchange(0));
        for (uint32_t h = 0; h < kHoldKinds; ++h)
        {
            text += Fmt("%s %s %u", h ? "," : "", holderNames[h], g_scarceHolders[s][h].load());
        }
    }
    return text;
}

bool BoardsGone(const uint8_t* aInstance);
extern std::atomic<uint32_t> g_removalAsked, g_removalFound, g_removalGameWrong;
extern std::atomic<uint64_t> g_totalRemovalGameWrong;
void LogSummary(const void* aManager)
{
    Cost cost(kCostSummary);
    std::string text = "last 20 s, wanted tier -> got tiers (x = no texture):";
    bool any = false;
    for (int p = 0; p < 2; ++p)
    for (int w = 0; w < kTiers; ++w)
    {
        uint32_t row[kTiers];
        uint32_t sum = 0;
        for (int g = 0; g < kTiers; ++g)
        {
            row[g] = g_picks[p][w][g].exchange(0);
            sum += row[g];
        }
        if (sum == 0)
        {
            continue;
        }
        any = true;
        text += Fmt("\n  %s wanted %d (%u):", p == 0 ? "first  " : "upgrade", w, sum);
        for (int g = 0; g < kTiers; ++g)
        {
            if (row[g])
            {
                text += g == kTiers - 1 ? Fmt(" x=%u", row[g]) : Fmt(" %d=%u", g, row[g]);
            }
        }
    }
    const uint32_t ok = g_acquireOk.exchange(0);
    const uint32_t fail = g_acquireFail.exchange(0);
    const uint32_t fallbacks = g_fallbacks.exchange(0);
    const std::string redraws = RedrawSummary(kSummaryMs / 1000.0);
    if (!any && !ok && !fail && !fallbacks && redraws.empty())
    {
        return;
    }

    const auto textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const auto textureCount = Read<uint32_t>(aManager, kMgrTextureCount);
    // Textures in use per size, out of held plus free (under the tile budget, free is what the page could cut now).
    uint32_t heldTier[kTiers] = {};
    uint32_t freeTier[kTiers] = {};
    PoolBySize(aManager, heldTier, freeTier);
    text += g_tileReady ? "\n  in use now (tile budget: held/held and could be cut now):" : "\n  in use now:";
    for (int t = 0; t < kTiers; ++t)
    {
        if (heldTier[t] + freeTier[t])
        {
            text += Fmt(" t%d %u/%u", t, heldTier[t], heldTier[t] + freeTier[t]);
        }
    }
    text += Fmt("\n  screen now %.0fx%.0f, pool planned for %ux%u%s", Read<float>(aManager, kMgrScreenW),
                Read<float>(aManager, kMgrScreenH), g_poolScreenW, g_poolScreenH,
                static_cast<uint32_t>(Read<float>(aManager, kMgrScreenW)) != g_poolScreenW ||
                        static_cast<uint32_t>(Read<float>(aManager, kMgrScreenH)) != g_poolScreenH
                    ? " (differs: the pool follows the game's resolution setting at start)"
                    : "");
    text += Fmt("\n  acquire ok %u, failed %u; fallbacks shown %u", ok, fail, fallbacks);
    if (const uint32_t asked = g_effectAsked.exchange(0))
    {
        const uint32_t none = g_effectNoneFree.exchange(0), refused = g_effectRefused.exchange(0);
        const std::string what = build::Is251() ? Fmt("%u textures asked for, %u REFUSED", asked, none + refused)
                                                : Fmt("%u widgets drawn with effects, %u WITHOUT them", asked, none + refused);
        text += Fmt("\n  effects: %s (%u no texture free, %u none big enough, of those %u would fit a half-size one); "
                    "room checks answered no %u (nothing lost); pool %u textures, least free %u; taken %u, longest side to 512/1024/2048/more: %u/%u/%u/%u",
                    what.c_str(), none, refused, g_effectRefusedHalf.exchange(0), g_effectRoomRefused.exchange(0), g_effectPoolSize.load(),
                    g_effectLeastFree.exchange(UINT32_MAX),
                    g_effectTaken.exchange(0), g_effectSizes[0].exchange(0), g_effectSizes[1].exchange(0),
                    g_effectSizes[2].exchange(0), g_effectSizes[3].exchange(0));
    }
    {
        std::lock_guard<std::mutex> lock(g_fallbackCallerMutex);
        std::vector<FallbackCaller> callers;
        for (const auto& [key, caller] : g_fallbackCallers)
        {
            callers.push_back(caller);
        }
        g_fallbackCallers.clear();
        std::sort(callers.begin(), callers.end(), [](const auto& a, const auto& b) { return a.count > b.count; });
        std::string list;
        for (size_t i = 0; i < callers.size() && i < 6; ++i)
        {
            list += Fmt("%s rva 0x%x < 0x%x < 0x%x %u", i ? "," : "", callers[i].rva[0], callers[i].rva[1],
                        callers[i].rva[2], callers[i].count);
        }
        text += "; shown by" + (list.empty() ? std::string(" none") : list);
    }
    if (void* layer = g_adLayer.load())
    {
        text += Fmt("\n  live ads now %u, most in this window %u, cap %u; fallbacks shown at the cap %u",
                    Read<uint32_t>(layer, kLayerInstanceCount), g_maxInstances.exchange(0),
                    AdCap(layer) == kNoLiveAdLimit ? 0u : AdCap(layer), // 0: none
                    g_fallbacksAtCap.exchange(0));
        const auto* entries = Read<const uint8_t*>(layer, kLayerInstancesEarly);
        const uint32_t live = Read<uint32_t>(layer, kLayerInstanceCount);
        uint32_t gone = 0;
        for (uint32_t i = 0; entries && i < live; ++i)
        {
            const auto* instance = Read<const uint8_t*>(entries, i * 16);
            gone += instance && BoardsGone(instance) ? 1 : 0;
        }
        text += Fmt("\n  unloaded boards: %u taken off their live ad of %u that left the layer; the game would have looked at another "
                    "board's ad for %u (session %llu); live ads whose boards have all unloaded now %u",
                    g_removalFound.exchange(0), g_removalAsked.exchange(0), g_removalGameWrong.exchange(0),
                    static_cast<unsigned long long>(g_totalRemovalGameWrong.load()), gone);
    }
    text += Fmt("\n  occlusion answers: hidden %u, visible or none %u", g_hiddenAnswers.exchange(0),
                g_visibleAnswers.exchange(0));
    text += redraws;
    if (void* layer = g_adLayer.load())
    {
        const auto* live = Read<const uint8_t*>(layer, kLayerInstancesEarly);
        const uint32_t count = Read<uint32_t>(layer, kLayerInstanceCount);
        uint64_t sum = 0;
        uint32_t most = 0;
        for (uint32_t i = 0; live && i < count; ++i)
        {
            if (const auto* instance = Read<const uint8_t*>(live + i * 0x10, 0))
            {
                const uint32_t weight = Read<uint32_t>(instance, kInstanceUpdateWeight);
                sum += weight;
                most = (std::max)(most, weight);
            }
        }
        const uint32_t budget = g_updateBudget ? g_updateBudget : Read<uint8_t>(layer, kLayerUpdateBudget);
        text += Fmt("\n  instance updates: budget %u a frame, weight (+0x18C) per live ad avg %.1f max %u, sum %llu: every "
                    "live ad updated once in about %.1f frames",
                    budget, count ? static_cast<double>(sum) / count : 0.0, most, static_cast<unsigned long long>(sum),
                    budget ? static_cast<double>(sum) / budget : 0.0);
    }
    {
        void* qob = g_qob.load();
        text += Fmt("\n  query-box cycle: cull pass %u, cull job %u, Swap %u (reset the counter %u), ProcessPending %u; "
                    "box updates counted now %u (limit 16384)%s",
                    g_doCullCalls.exchange(0), g_cullJobCalls.exchange(0), g_swapCalls.exchange(0),
                    g_swapResets.exchange(0), g_pendingCalls.exchange(0),
                    qob ? Read<uint32_t>(qob, build::Is251() ? kSceneUpdatesThisFrame251 : kQobUpdatesThisFrame) : 0,
                    build::Is251() ? "; on 2.51 the cull pass and Swap are part of larger functions and stay at 0" : "");
    }
    text += Fmt("\n  refused ad box moves queued for retry: %u (session %llu)", g_boxRetries.exchange(0),
                g_totalBoxRetries.load());
    text += Fmt("\n  component box moves (component ads, street signs, screens): accepted %u, refused (the game "
                "pushes again) %u, no answer %u",
                g_compBoxAccepted.exchange(0), g_compBoxRefused.exchange(0), g_compBoxNoAnswer.exchange(0));
    text += LatencySummary();
    text += Fmt("\n  ad picks: %u; same slot again: same ad %u, different ad after the fallback %u, different ad "
                "while live %u; kept by SameAdOnReturn %u, no longer listed %u; shown animated in place of static %u (twin refused by the "
                "board's shape %u); missing animated layout sent to the static ad %u; plugin picks %u (%u of an unused ad; a nearby repeat avoided %u, every ad already nearby %u, left to the game %u); boards switched to their district's group %u",
                g_adPicks.exchange(0), g_adRepickSame.exchange(0), g_adRepickRespawn.exchange(0),
                g_adRepickLive.exchange(0), g_adKept.exchange(0), g_adUnlisted.exchange(0), g_adAnimated.exchange(0),
                g_adAnimatedRefused.exchange(0), g_adBrokenTwin.exchange(0), g_varietyPicks.exchange(0), g_varietyUnused.exchange(0),
                g_varietyAvoided.exchange(0), g_varietyAllNearby.exchange(0), g_varietyToGame.exchange(0),
                g_districtSwitched.exchange(0));
    {
        size_t tracked = 0, unloadable = 0;
        {
            std::lock_guard<std::mutex> lock(g_trackedMutex);
            tracked = g_tracked.size();
            unloadable = g_unshowableShapes.size();
        }
        text += Fmt("\n  stuck ads: %zu boards registered; empty overrides turned off %u; queued again: no layout for the shape %u, "
                    "no ad picked %u, ad file not loaded %u; live after being queued again %u, given up %u; ads that "
                    "cannot be shown, whole or on one shape, this session %zu",
                    tracked, g_recoverEmpty.exchange(0), g_recoverLoad.exchange(0), g_recoverNoAd.exchange(0),
                    g_recoverLost.exchange(0), g_recoverLive.exchange(0), g_recoverGaveUp.exchange(0), unloadable);
    }
    {
        // Boards whose ad another board within the nearby range also shows, now.
        std::lock_guard<std::mutex> lock(g_liveBoardMutex);
        uint32_t repeated = 0;
        for (const auto& [wrapper, board] : g_liveBoards)
        {
            for (const auto& [other, o] : g_liveBoards)
            {
                const float dx = o.x - board.x, dy = o.y - board.y, dz = o.z - board.z;
                if (other != wrapper && o.ad == board.ad &&
                    std::sqrt(dx * dx + dy * dy + dz * dz) < NearbyRadius(board.size, o.size))
                {
                    ++repeated;
                    break;
                }
            }
        }
        uint32_t within[3] = {};
        const float kWithin[3] = {30.0f, 60.0f, 120.0f};
        std::vector<float> sizes;
        for (const auto& [wrapper, board] : g_liveBoards)
        {
            sizes.push_back(board.size);
            float nearest = FLT_MAX;
            for (const auto& [other, o] : g_liveBoards)
            {
                if (other != wrapper && o.ad == board.ad)
                {
                    const float dx = o.x - board.x, dy = o.y - board.y, dz = o.z - board.z;
                    nearest = (std::min)(nearest, std::sqrt(dx * dx + dy * dy + dz * dz));
                }
            }
            for (int i = 0; i < 3; ++i)
            {
                within[i] += nearest < kWithin[i] ? 1 : 0;
            }
        }
        std::sort(sizes.begin(), sizes.end());
        auto at = [&](double q) { return sizes.empty() ? 0.0f : sizes[static_cast<size_t>(q * (sizes.size() - 1))]; };
        text += Fmt("\n  nearby repeats: boards whose ad a board within the nearby range also shows %u of %zu; another "
                    "board with the same ad within 30 m %u, 60 m %u, 120 m %u; board size median %.1f m, 90%% %.1f m, "
                    "largest %.1f m",
                    repeated, g_liveBoards.size(), within[0], within[1], within[2], at(0.5), at(0.9), at(1.0));
    }
    text += Fmt("\n  shrink: tried %u, got a smaller texture %u; due with no size free between held and wanted %u; held "
                "size not needed by another ad %u",
                g_shrinkTries.exchange(0), g_shrunk.exchange(0), g_shrinkNoneBetween.exchange(0),
                g_shrinkNotNeeded.exchange(0));
    {
        size_t places = 0;
        {
            std::lock_guard<std::mutex> lock(g_rememberMutex);
            places = g_rememberedSize.size();
        }
        text += Fmt("\n  remembered size, ads with no texture: wanted size raised to the size held before %u calls, already it "
                    "%u; places remembered %zu",
                    g_rememberedRaised.exchange(0), g_rememberedSame.exchange(0), places);
    }
    text += Fmt("\n  re-picks refused before the pick: no bigger texture needed and no shrink due %u, the ad is out of view %u",
                g_upgradesBlockedNoNeed.exchange(0), g_upgradesBlockedOutOfView.exchange(0));
    {
        size_t repickers = 0;
        {
            std::lock_guard<std::mutex> lock(g_refusedRepickMutex);
            repickers = g_refusedRepickers.size();
            g_refusedRepickers.clear();
        }
        text += Fmt("\n  re-picks refused, by trigger (wants bigger / same size / smaller): out of view %u/%u/%u, in view "
                    "%u/%u/%u; holders %zu",
                    g_refusedRepickBy[0][0].exchange(0), g_refusedRepickBy[0][1].exchange(0),
                    g_refusedRepickBy[0][2].exchange(0), g_refusedRepickBy[1][0].exchange(0),
                    g_refusedRepickBy[1][1].exchange(0), g_refusedRepickBy[1][2].exchange(0), repickers);
        text += TileSummary(aManager);
        if (const std::string lowest = LowestSpace(); !lowest.empty())
        {
            text += "\n  lowest texture space this session: " + lowest;
        }
        text += Fmt("\n  re-picks the tick no longer asks for: out of view %u, in view %u; growth check %s",
                    g_repicksSkipped[0].exchange(0), g_repicksSkipped[1].exchange(0),
                    g_growthCheckPatched ? "off" : "on (not patched)");
    }
    {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        const double usPerTick = 1e6 / static_cast<double>(f.QuadPart);
        const uint32_t jobs = g_drawJobs.exchange(0);
        const double total = static_cast<double>(g_drawJobTicks.exchange(0)) * usPerTick;
        text += Fmt("\n  draw jobs (one per redraw, on job threads): %u, average %.1f us, most %.1f us, over 1 ms %u; %.1f ms in all",
                    jobs, jobs ? total / jobs : 0.0, static_cast<double>(g_drawJobMaxTicks.exchange(0)) * usPerTick,
                    g_drawJobsOver1Ms.exchange(0), total / 1000.0);
        text += Fmt("\n  frames between two redraws of one ad: 1 %u, 2 %u, 3 %u, 4 or more %u; redraw requests %u, ad still "
                    "queued %u",
                    g_redrawGap[0].exchange(0), g_redrawGap[1].exchange(0), g_redrawGap[2].exchange(0),
                    g_redrawGap[3].exchange(0), g_addCalls.exchange(0), g_addWhileQueued.exchange(0));
    }
    {
        std::vector<uint32_t> waits;
        size_t waiting = 0;
        {
            std::lock_guard<std::mutex> lock(g_createMutex);
            waits.swap(g_createWaitMs);
            waiting = g_createFailSince.size();
        }
        std::sort(waits.begin(), waits.end());
        text += Fmt("\n  create instance: %u calls, %u returned nothing; %zu ads went live after failing, wait median %u "
                    "ms, max %u ms; %zu failing now",
                    g_createCalls.exchange(0), g_createFails.exchange(0), waits.size(),
                    waits.empty() ? 0u : waits[waits.size() / 2], waits.empty() ? 0u : waits.back(), waiting);
    }
    {
        size_t pending = 0, held = 0;
        {
            std::lock_guard<std::mutex> lock(g_bindMutex);
            pending = g_pendingBind.size();
            held = g_heldTextures.size();
        }
        text += Fmt("\n  draw before show: binds held %u, applied at the draw %u, bound at once (same texture) %u, "
                    "waiting now %zu (dropped with their ad gone %u); old textures held back %u, returned %u, held now %zu; redraw on return: picture kept %u, "
                    "fallback shown %u (no texture held %u, never shown a picture %u, swap waiting %u, other texture shown "
                    "%u, DrawBeforeShow off %u)",
                    g_bindsHeld.exchange(0), g_bindsApplied.exchange(0), g_bindsAtOnce.exchange(0), pending,
                    g_pendingBindsPruned.exchange(0), g_texturesHeldBack.exchange(0), g_texturesReturned.exchange(0), held, g_redrawFallbacksKept.exchange(0),
                    g_redrawFallbacksShown.exchange(0), g_redrawFallbackWhy[0].exchange(0), g_redrawFallbackWhy[1].exchange(0),
                    g_redrawFallbackWhy[2].exchange(0), g_redrawFallbackWhy[3].exchange(0), g_redrawFallbackWhy[4].exchange(0));
        text += RefusedSummary();
    }
    if (g_diagnostics)
    {
        text += Fmt("\n  given back while shown: textures given back while the board still showed them %u in view, %u out "
                    "of view; held-back textures returned while a board still showed them %u",
                    g_releasedWhileShownInView.exchange(0), g_releasedWhileShownOutOfView.exchange(0),
                    g_returnedWhileShown.exchange(0));
    }
    if (void* layer = g_adLayer.load())
    {
        text += SharingSummary(layer, textures, textureCount);
    }
    {
        float median = -1.0f;
        {
            std::lock_guard<std::mutex> lock(g_demandMutex);
            if (!g_givenDistances.empty())
            {
                auto mid = g_givenDistances.begin() + g_givenDistances.size() / 2;
                std::nth_element(g_givenDistances.begin(), mid, g_givenDistances.end());
                median = *mid;
                g_givenDistances.clear();
            }
        }
        const uint32_t sameSize = g_givenSameSize.exchange(0), otherSize = g_givenOtherSize.exchange(0);
        const uint32_t first = g_demandKind[0].exchange(0), upgrade = g_demandKind[1].exchange(0),
                       spawn = g_demandKind[2].exchange(0);
        text += Fmt("\n  low-water mark: keep %u free across the sizes; passes with a size below it %u, textures given back by "
                    "out-of-view ads %u, passes still short after %u (each waits %llu ms); fewest free seen %u",
                    g_lowWaterTarget.load(), g_lowWaterPasses.exchange(0), g_lowWaterReleased.exchange(0),
                    g_lowWaterShort.exchange(0), kLowWaterBackoffMs, g_lowWaterFreeMin.exchange(UINT32_MAX));
        text += Fmt("\n  texture priority: in-view ads refused a texture %u (first pick %u, upgrade %u, spawn blocked by an "
                    "empty pool %u), street signs in view refused one %u; of both, one was free by the release pass %u; given up by out-of-view ads %u (the size wanted "
                    "%u), their distance median %.0f m; none to give %u; refused picks that are no need: a smaller size "
                    "%u, not an ad instance %u, out of view %u; fallback bound on the ad that gave one up %u, not bound %u; "
                    "upgrades left waiting for their own size %u",
                    first + upgrade + spawn, first, upgrade, spawn, g_demandSigns.exchange(0), g_demandFree.exchange(0),
                    sameSize + otherSize, sameSize, median, g_demandUnmet.exchange(0), g_refusedShrink.exchange(0),
                    g_refusedNotAd.exchange(0), g_refusedOutOfView.exchange(0), g_fallbackBound.exchange(0),
                    g_fallbackNotBound.exchange(0), g_givenSkippedSize.exchange(0));
        text += ScarceSummary();
    }
    text += Fmt("\n  leaving view: ads kept their texture %u times, signs kept theirs %u, given back %u; other releases %u; "
                "pool empty when an in-view ad could spawn %u",
                g_texturesKept.exchange(0), g_signTexturesKept.exchange(0), g_texturesReleasedOutOfView.exchange(0),
                g_texturesReleasedOther.exchange(0),
                g_spawnPoolEmpty.exchange(0));
    text += HolderSummary();
    text += SeenSummary();
    text += Fmt("\n  component ads: picks %u (positions local to their entity, not remembered %u)",
                g_componentPicks.exchange(0), g_componentLocalOnly.exchange(0));
    text += Fmt("\n  pending ads in view by kind: node %u, component %u, other %u", g_pendingNodeWrappers.exchange(0),
                g_pendingComponentWrappers.exchange(0), g_pendingOtherWrappers.exchange(0));
    text += Fmt("\n  ad distances read: node boards %u, component boards %u, none readable %u; last component local "
                "(%.1f, %.1f, %.1f), world (%.1f, %.1f, %.1f)",
                g_distNode.exchange(0), g_distComponent.exchange(0), g_distUnknown.exchange(0), g_componentLocal[0],
                g_componentLocal[1], g_componentLocal[2], g_componentWorld[0], g_componentWorld[1], g_componentWorld[2]);
    {
        std::string spread;
        for (int i = 0; i < kDistanceBuckets; ++i)
        {
            const uint32_t n = g_liveDistance[i].exchange(0);
            spread += i == 0 ? Fmt("<%.0f m %u", kDistanceEdges[0], n)
                    : i == kDistanceBuckets - 1 ? Fmt(", %.0f+ %u", kDistanceEdges[i - 1], n)
                                                : Fmt(", %.0f-%.0f %u", kDistanceEdges[i - 1], kDistanceEdges[i], n);
        }
        text += Fmt("\n  went live at: %s", spread.c_str());
        text += CostSummary();
        text += FrameSummary();
    }
    text += Fmt("\n  out-of-view release: flag %u, calls %u, released for an ad in view %u (out of view under the delay %u), "
                "held %u; pending ads in view %u, at the cap %u",
                *reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) +
                                                  kReleaseOutOfViewFlagRva),
                g_releaseCalls.exchange(0), g_releasedOnDemand.exchange(0), g_releasedUnderDelay.exchange(0),
                g_releaseHeld.exchange(0), g_inViewCalls.exchange(0), g_inViewAtCap.exchange(0));
    if (void* signs = g_signLayer.load())
    {
        text += Fmt("\n  street signs: live now %u, most %u; fallbacks shown %u; spawn asks (pending, passed the "
                    "visibility test) %u, message screens live %u; frustum tests passed %u, failed with the "
                    "component's +0x88 bit 2 clear %u, failed outside the frustum %u, no component %u; frustum updates from the pending loop in %u / out %u, "
                    "from elsewhere in %u / out %u (last caller +0x%llx)",
                    Read<uint32_t>(signs, kLayerInstanceCount), g_signMax.exchange(0),
                    g_signFallbacks.exchange(0), g_signSpawnAsks.exchange(0),
                    Read<uint32_t>(signs, 0x304), g_signFrustumPass.exchange(0),
                    g_signFrustumNoBit.exchange(0), g_signFrustumOutside.exchange(0), g_signFrustumNoComponent.exchange(0),
                    g_signPendingIn.exchange(0), g_signPendingOut.exchange(0), g_signOtherIn.exchange(0),
                    g_signOtherOut.exchange(0), static_cast<unsigned long long>(g_signOtherCaller.load()));
    }
    text += Fmt("\n  query boxes, ads: pending %u, culled %u, seen %u", g_qobAdPending.exchange(0),
                g_qobAdCulled.exchange(0), g_qobAdSeen.exchange(0));
    text += Fmt("\n  picks the unsorted list would have got wrong: %u (session %llu)", g_scanMisses.exchange(0),
                g_totalScanMisses.load());
    if (const uint32_t named = g_misnamedFixed.exchange(0))
    {
        text += Fmt("\n  boards locked to an ad id the game lacks, given the real ad of that brand: %u", named);
    }
    if (g_testPattern)
    {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        const double perMs = 1000.0 / static_cast<double>(frequency.QuadPart);
        text += Fmt("\n  test pattern: set on %u boards, refused by %u, on %u loaded with a fixed ad; %u stand-in and district pictures painted, %u of an unexpected size left alone; painting took %.1f ms, the slowest picture %.2f ms", g_patternBoards.exchange(0), g_patternRefused.exchange(0), g_patternFixed.exchange(0), g_patternPictures.exchange(0), g_patternPicturesOdd.exchange(0), g_patternPaintTicks.exchange(0) * perMs, g_patternPaintMost.exchange(0) * perMs);
    }
    text += Fmt("\n  session: %llu picks, %llu smaller than wanted, %llu with no texture, %llu fallbacks",
                g_totalPicks.load(), g_totalDowngrades.load(), g_totalFails.load(), g_totalFallbacks.load());
    Log(text);
}

// Tile budget (TileBudget=1). The shared page is a grid of 2048 px cells. A square of any size from 2048 to 32 px sits on
// a multiple of its own size, so a cell splits into four 1024s, each of those into four 512s, and so on; four free
// siblings join back into their parent. A page record has no fixed size: the pick writes a free square's rectangle,
// pixel size and tier into a free record. The textures of their own (2048 px) are kept for 2048 px asks.
constexpr uint32_t kTileLevels = kLowestTier + 1;
constexpr uint32_t kTileNodesPerCell = ((1u << (2 * kTileLevels)) - 1) / 3;
constexpr uint32_t kTileRecords = 1024; // page records made at Initialize; caps the textures that can exist at once
std::mutex g_tileMutex;
struct TileTemplate
{
    float width = 0.0f, height = 0.0f;
    bool seen = false;
};
TileTemplate g_tileTemplate[kTileLevels];
std::vector<uint8_t> g_tileIsPage; // record -> 1 for a record in the shared page
std::vector<int32_t> g_tileOf;     // record -> the square it holds, -1 for none
uint32_t g_tileCellsX = 0, g_tileCellsY = 0;
std::vector<uint8_t> g_tileState;  // square: 0 part of a bigger free or held square, 1 free, 2 split, 3 held
std::vector<int32_t> g_tileFreePos;
std::vector<uint32_t> g_tileFree[kTileLevels];
float g_tileCoverageScale = 0.0f;  // the constant RecalculateScreenCoverage multiplies width by height by
std::atomic<uint32_t> g_tileTaken[kTileLevels]{};
std::atomic<uint32_t> g_tileNoSpace{0}, g_tileNoRecord{0}, g_tileGiven{0}, g_tileJoined{0}, g_tileSplit{0};
const build::Address kCoverageScaleRva{0x37ba1f4, 0x0}; // movss xmm2, [rip+0xfe4624] at 0x1427d5bc8

constexpr uint32_t TileLevelOffset(uint32_t aLevel)
{
    return ((1u << (2 * aLevel)) - 1) / 3;
}

uint32_t TileId(uint32_t aCell, uint32_t aLevel, uint32_t aIndex)
{
    return aCell * kTileNodesPerCell + TileLevelOffset(aLevel) + aIndex;
}

uint32_t TileLevelOf(uint32_t aNode)
{
    const uint32_t local = aNode % kTileNodesPerCell;
    uint32_t level = 0;
    while (level + 1 < kTileLevels && local >= TileLevelOffset(level + 1))
    {
        ++level;
    }
    return level;
}

// The square's top-left corner in page pixels.
void TileCorner(uint32_t aNode, uint32_t& aX, uint32_t& aY)
{
    const uint32_t cell = aNode / kTileNodesPerCell;
    const uint32_t level = TileLevelOf(aNode);
    const uint32_t index = aNode % kTileNodesPerCell - TileLevelOffset(level);
    const uint32_t side = 1u << level;
    const uint32_t size = kTopSize >> level;
    aX = (cell % g_tileCellsX) * kTopSize + (index % side) * size;
    aY = (cell / g_tileCellsX) * kTopSize + (index / side) * size;
}

void TilePushFree(uint32_t aNode, uint32_t aLevel)
{
    g_tileState[aNode] = 1;
    g_tileFreePos[aNode] = static_cast<int32_t>(g_tileFree[aLevel].size());
    g_tileFree[aLevel].push_back(aNode);
}

void TileRemoveFree(uint32_t aNode, uint32_t aLevel)
{
    auto& list = g_tileFree[aLevel];
    const int32_t pos = g_tileFreePos[aNode];
    const uint32_t last = list.back();
    list[pos] = last;
    g_tileFreePos[last] = pos;
    list.pop_back();
    g_tileFreePos[aNode] = -1;
}

bool TileReset(uint32_t aPageW, uint32_t aPageH)
{
    if (!aPageW || !aPageH || aPageW % kTopSize || aPageH % kTopSize)
    {
        return false;
    }
    g_tileCellsX = aPageW / kTopSize;
    g_tileCellsY = aPageH / kTopSize;
    const uint32_t cells = g_tileCellsX * g_tileCellsY;
    g_tileState.assign(static_cast<size_t>(cells) * kTileNodesPerCell, 0);
    g_tileFreePos.assign(g_tileState.size(), -1);
    for (auto& list : g_tileFree)
    {
        list.clear();
    }
    for (uint32_t c = 0; c < cells; ++c)
    {
        TilePushFree(TileId(c, 0, 0), 0);
    }
    return true;
}

// A free square of the level, split from the nearest bigger free one when none is free at it; -1 when the page has
// none. A square already split is used before a whole one is broken up.
int32_t TileTake(uint32_t aLevel)
{
    int32_t from = -1;
    for (int32_t l = static_cast<int32_t>(aLevel); l >= 0 && from < 0; --l)
    {
        if (!g_tileFree[l].empty())
        {
            from = l;
        }
    }
    if (from < 0)
    {
        return -1;
    }
    uint32_t node = g_tileFree[from].back();
    TileRemoveFree(node, static_cast<uint32_t>(from));
    for (uint32_t l = static_cast<uint32_t>(from); l < aLevel; ++l)
    {
        const uint32_t cell = node / kTileNodesPerCell;
        const uint32_t index = node % kTileNodesPerCell - TileLevelOffset(l);
        const uint32_t side = 1u << l;
        const uint32_t x = index % side, y = index / side;
        g_tileState[node] = 2;
        uint32_t kids[4];
        for (uint32_t k = 0; k < 4; ++k)
        {
            kids[k] = TileId(cell, l + 1, (2 * y + k / 2) * (2 * side) + 2 * x + k % 2);
        }
        for (uint32_t k = 1; k < 4; ++k)
        {
            TilePushFree(kids[k], l + 1);
        }
        ++g_tileSplit;
        node = kids[0];
    }
    g_tileState[node] = 3;
    return static_cast<int32_t>(node);
}

// Gives a square back, joining four free siblings into their parent as far up as they go.
void TileGive(uint32_t aNode)
{
    uint32_t node = aNode;
    uint32_t level = TileLevelOf(node);
    const uint32_t cell = node / kTileNodesPerCell;
    for (;;)
    {
        if (level == 0)
        {
            TilePushFree(node, 0);
            return;
        }
        const uint32_t index = node % kTileNodesPerCell - TileLevelOffset(level);
        const uint32_t side = 1u << level;
        const uint32_t px = (index % side) / 2, py = (index / side) / 2;
        uint32_t siblings[4];
        bool allFree = true;
        for (uint32_t k = 0; k < 4; ++k)
        {
            siblings[k] = TileId(cell, level, (2 * py + k / 2) * side + 2 * px + k % 2);
            allFree = allFree && (siblings[k] == node || g_tileState[siblings[k]] == 1);
        }
        if (!allFree)
        {
            TilePushFree(node, level);
            return;
        }
        for (uint32_t k = 0; k < 4; ++k)
        {
            if (siblings[k] != node)
            {
                TileRemoveFree(siblings[k], level);
            }
            g_tileState[siblings[k]] = 0;
        }
        ++g_tileJoined;
        --level;
        node = TileId(cell, level, py * (side / 2) + px);
    }
}

// Squares of records back on the free list return to the page. Call with the manager's lock and g_tileMutex held.
void TileSync(const void* aManager)
{
    const auto* freeList = Read<const uint32_t*>(aManager, kMgrFree);
    const uint32_t freeCount = Read<uint32_t>(aManager, kMgrFreeCount);
    for (uint32_t i = 0; freeList && i < freeCount; ++i)
    {
        const uint32_t record = freeList[i];
        if (record < g_tileOf.size() && g_tileOf[record] >= 0)
        {
            TileGive(static_cast<uint32_t>(g_tileOf[record]));
            g_tileOf[record] = -1;
            ++g_tileGiven;
        }
    }
}

// Free records on the free list: a page record with no square, and a 2048 px texture of its own.
void TileFreeRecords(const void* aManager, int32_t& aPageAt, int32_t& aOwnAt)
{
    aPageAt = -1;
    aOwnAt = -1;
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const auto* freeList = Read<const uint32_t*>(aManager, kMgrFree);
    const uint32_t freeCount = Read<uint32_t>(aManager, kMgrFreeCount);
    const uint32_t textureCount = Read<uint32_t>(aManager, kMgrTextureCount);
    for (uint32_t i = 0; textures && freeList && i < freeCount && (aPageAt < 0 || aOwnAt < 0); ++i)
    {
        const uint32_t record = freeList[i];
        if (record >= textureCount || record >= g_tileIsPage.size())
        {
            continue;
        }
        if (g_tileIsPage[record])
        {
            if (aPageAt < 0)
            {
                aPageAt = static_cast<int32_t>(i);
            }
        }
        else if (aOwnAt < 0 && TexTier(textures, record) == 0)
        {
            aOwnAt = static_cast<int32_t>(i);
        }
    }
}

// Textures of each size that can be had now: the page's free squares of that size or bigger, each counted in squares of
// that size, plus a free texture of its own for 2048 px. Call with the manager's lock held.
void TileFreeBySize(const void* aManager, uint32_t aOut[kTiers])
{
    std::lock_guard<std::mutex> lock(g_tileMutex);
    TileSync(aManager);
    int32_t pageAt = -1, ownAt = -1;
    TileFreeRecords(aManager, pageAt, ownAt);
    for (uint32_t t = 0; t < kTiers; ++t)
    {
        uint64_t n = 0;
        for (uint32_t l = 0; pageAt >= 0 && t < kTileLevels && l <= t; ++l)
        {
            n += static_cast<uint64_t>(g_tileFree[l].size()) << (2 * (t - l));
        }
        if (t == 0 && ownAt >= 0)
        {
            ++n;
        }
        aOut[t] = static_cast<uint32_t>((std::min)(n, static_cast<uint64_t>(65535)));
    }
}

// Whether a texture of the size can be had now. Call with the manager's lock held.
bool TileHasSize(const void* aManager, uint32_t aTier)
{
    std::lock_guard<std::mutex> lock(g_tileMutex);
    TileSync(aManager);
    int32_t pageAt = -1, ownAt = -1;
    TileFreeRecords(aManager, pageAt, ownAt);
    if (aTier == 0 && ownAt >= 0)
    {
        return true;
    }
    for (uint32_t l = 0; pageAt >= 0 && aTier < kTileLevels && l <= aTier; ++l)
    {
        if (!g_tileFree[l].empty())
        {
            return true;
        }
    }
    return false;
}

// Share of the page kept free under the tile budget: below it, out-of-view ads give their squares back.
constexpr uint32_t kTileFreePercent = 10;
// Page records kept free under the tile budget. Every ad, sign and screen texture takes one of kTileRecords, and with none
// free the game starts no new ad: below this, out-of-view ads give theirs back, as they do for the page's space.
constexpr uint32_t kRecordReserve = 64;
std::atomic<uint32_t> g_tileLowReleased{0}, g_tileBlockReleased{0}, g_tileBlockCleared{0}, g_tileBlockNone{0};

uint64_t TileFreePixels()
{
    uint64_t pixels = 0;
    for (uint32_t l = 0; l < kTileLevels; ++l)
    {
        const uint64_t edge = kTopSize >> l;
        pixels += g_tileFree[l].size() * edge * edge;
    }
    return pixels;
}

// The block of the level a square sits in, as a key over the whole page; the level is part of the key.
uint64_t TileBlockKey(uint32_t aNode, uint32_t aLevel)
{
    uint32_t x = 0, y = 0;
    TileCorner(aNode, x, y);
    const uint32_t size = kTopSize >> aLevel;
    return (static_cast<uint64_t>(aLevel) << 56) | (static_cast<uint64_t>(y / size) << 28) | (x / size);
}

// The pick under the tile budget: the wanted size, else the nearest smaller one down to the largest allowed tier.
// Takes the record off the free list as the game's pick does (DynArray::RemoveAt). Called with the manager's lock held.
int32_t TilePick(void* aManager, const void* aRequester, uint32_t aMaxTier)
{
    std::lock_guard<std::mutex> lock(g_tileMutex);
    TileSync(aManager);
    auto* textures = Read<uint8_t*>(aManager, kMgrTextures);
    auto* freeList = Read<uint32_t*>(aManager, kMgrFree);
    auto* freeCount = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(aManager) + kMgrFreeCount);
    if (!textures || !freeList || !aRequester)
    {
        return -1;
    }
    int32_t pageAt = -1, ownAt = -1;
    TileFreeRecords(aManager, pageAt, ownAt);
    const uint32_t wanted = WantedTier(aManager, aRequester);
    const uint32_t last = (std::min)(aMaxTier, kLowestTier);
    for (uint32_t t = wanted; t <= last; ++t)
    {
        int32_t at = -1;
        if (t == 0 && ownAt >= 0)
        {
            at = ownAt;
        }
        else if (pageAt >= 0)
        {
            const int32_t node = TileTake(t);
            if (node >= 0)
            {
                at = pageAt;
                const uint32_t record = freeList[at];
                uint8_t* entry = textures + static_cast<size_t>(record) * kTexStride;
                uint32_t x = 0, y = 0;
                TileCorner(static_cast<uint32_t>(node), x, y);
                const float size = static_cast<float>(kTopSize >> t);
                const float width = g_tileTemplate[t].seen ? g_tileTemplate[t].width : size;
                const float height = g_tileTemplate[t].seen ? g_tileTemplate[t].height : size;
                *reinterpret_cast<float*>(entry + 0x00) = width;
                *reinterpret_cast<float*>(entry + 0x04) = height;
                const float area = Read<float>(aManager, kMgrScreenW) * Read<float>(aManager, kMgrScreenH);
                if (g_tileCoverageScale > 0.0f && area > 0.0f)
                {
                    *reinterpret_cast<float*>(entry + 0x08) = width * height * g_tileCoverageScale / area;
                }
                auto* rect = reinterpret_cast<float*>(entry + kTexRect);
                rect[0] = static_cast<float>(x) / static_cast<float>(g_pageW);
                rect[1] = static_cast<float>(y) / static_cast<float>(g_pageH);
                rect[2] = (static_cast<float>(x) + size) / static_cast<float>(g_pageW);
                rect[3] = (static_cast<float>(y) + size) / static_cast<float>(g_pageH);
                *reinterpret_cast<uint32_t*>(entry + kTexTier) = t;
                g_tileOf[record] = node;
            }
        }
        if (at < 0)
        {
            continue;
        }
        const uint32_t record = freeList[at];
        std::memmove(freeList + at, freeList + at + 1, (static_cast<size_t>(*freeCount) - at - 1) * sizeof(uint32_t));
        --*freeCount;
        ++g_tileTaken[t];
        return static_cast<int32_t>(record);
    }
    ++(pageAt < 0 ? g_tileNoRecord : g_tileNoSpace);
    return -1;
}

// After Initialize: which records are in the page, the pixel size Initialize gave each tier, and an empty page.
void TileSetUp(void* aManager, const void* aPage)
{
    std::lock_guard<std::mutex> lock(g_tileMutex);
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const uint32_t count = Read<uint32_t>(aManager, kMgrTextureCount);
    g_tileIsPage.assign(count, 0);
    g_tileOf.assign(count, -1);
    for (auto& tile : g_tileTemplate)
    {
        tile = TileTemplate{};
    }
    uint32_t pageRecords = 0;
    for (uint32_t i = 0; textures && i < count; ++i)
    {
        const uint8_t* entry = textures + static_cast<size_t>(i) * kTexStride;
        const uint32_t tier = Read<uint32_t>(entry, kTexTier);
        if (tier < kTileLevels && !g_tileTemplate[tier].seen)
        {
            g_tileTemplate[tier] = TileTemplate{Read<float>(entry, 0x00), Read<float>(entry, 0x04), true};
        }
        if (Read<const void*>(entry, kTexObject) == aPage)
        {
            g_tileIsPage[i] = 1;
            ++pageRecords;
        }
    }
    g_tileCoverageScale = kCoverageScaleRva.Exists() ? *reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) +
                                                                                      kCoverageScaleRva)
                                                     : 100.0f;
    g_tileReady = TileReset(g_pageW, g_pageH);
    std::string sizes;
    for (uint32_t t = 0; t < kTileLevels; ++t)
    {
        sizes += Fmt(" %ux%u", static_cast<uint32_t>(g_tileTemplate[t].width), static_cast<uint32_t>(g_tileTemplate[t].height));
    }
    Log(Fmt("tile budget: %s; page %ux%u in %u cells of 2048 px, %u page records, %u of their own; sizes Initialize "
            "gave 2048 to 32 px:%s; coverage scale %.3f",
            g_tileReady ? "on" : "OFF, the page is not a whole number of 2048 px cells", g_pageW, g_pageH,
            g_tileCellsX * g_tileCellsY, pageRecords, count - pageRecords, sizes.c_str(), g_tileCoverageScale));
}

// For the summary: squares held and free by size, what the pick could not get, and a check that no two held squares
// overlap and every record's rectangle is its tier's size.
std::string TileSummary(const void* aManager)
{
    if (!g_tileReady)
    {
        return {};
    }
    // Runs from the summary, which can be inside the pick with the manager's lock held: reads under g_tileMutex only.
    std::lock_guard<std::mutex> lock(g_tileMutex);
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const uint32_t count = Read<uint32_t>(aManager, kMgrTextureCount);
    uint32_t held[kTileLevels] = {};
    struct Box
    {
        uint32_t x, y, size;
    };
    std::vector<Box> boxes;
    uint32_t wrong = 0;
    for (uint32_t r = 0; r < g_tileOf.size() && r < count; ++r)
    {
        if (g_tileOf[r] < 0)
        {
            continue;
        }
        const uint32_t node = static_cast<uint32_t>(g_tileOf[r]);
        const uint32_t level = TileLevelOf(node);
        ++held[level];
        uint32_t x = 0, y = 0;
        TileCorner(node, x, y);
        boxes.push_back({x, y, kTopSize >> level});
        const uint8_t* entry = textures + static_cast<size_t>(r) * kTexStride;
        const float w = (Read<float>(entry, kTexRect + 8) - Read<float>(entry, kTexRect)) * static_cast<float>(g_pageW);
        if (Read<uint32_t>(entry, kTexTier) != level || std::fabs(w - static_cast<float>(kTopSize >> level)) > 0.5f ||
            g_tileState[node] != 3)
        {
            ++wrong;
        }
    }
    uint32_t overlaps = 0;
    for (size_t i = 0; i < boxes.size(); ++i)
    {
        for (size_t j = i + 1; j < boxes.size(); ++j)
        {
            const Box& a = boxes[i];
            const Box& b = boxes[j];
            overlaps += a.x < b.x + b.size && b.x < a.x + a.size && a.y < b.y + b.size && b.y < a.y + a.size ? 1 : 0;
        }
    }
    uint64_t freePixels = 0;
    std::string freeText, heldText, takenText;
    for (uint32_t l = 0; l < kTileLevels; ++l)
    {
        const uint64_t edge = kTopSize >> l;
        freePixels += g_tileFree[l].size() * edge * edge;
        freeText += Fmt("%s%zu", l ? "/" : "", g_tileFree[l].size());
        heldText += Fmt("%s%u", l ? "/" : "", held[l]);
        takenText += Fmt("%s%u", l ? "/" : "", g_tileTaken[l].exchange(0));
    }
    const uint64_t pagePixels = static_cast<uint64_t>(g_pageW) * g_pageH;
    return Fmt("\n  tile budget, 2048/1024/512/256/128/64/32 px: held %s, free squares %s, %.1f of %.1f M pixels free; "
               "picks %s, no space %u, no free record %u; squares split %u, joined %u, given back %u; kept %u%% free: "
               "released %u; blocks cleared for an ad in view %u (squares %u), none clearable %u; check: %u held, %u "
               "not their size, %u overlapping pairs",
               heldText.c_str(), freeText.c_str(), static_cast<double>(freePixels) / 1e6,
               static_cast<double>(pagePixels) / 1e6, takenText.c_str(), g_tileNoSpace.exchange(0),
               g_tileNoRecord.exchange(0), g_tileSplit.exchange(0), g_tileJoined.exchange(0), g_tileGiven.exchange(0),
               kTileFreePercent, g_tileLowReleased.exchange(0), g_tileBlockCleared.exchange(0),
               g_tileBlockReleased.exchange(0), g_tileBlockNone.exchange(0), static_cast<uint32_t>(boxes.size()), wrong,
               overlaps);
}

// Textures by size: held, and free. Under the tile budget a free page record keeps the size of its last square, so free
// is what the page could cut now (each free square counted in squares of that size) plus a free 2048 px texture of its
// own.
void PoolBySize(const void* aManager, uint32_t aHeld[kTiers], uint32_t aFree[kTiers])
{
    for (uint32_t t = 0; t < kTiers; ++t)
    {
        aHeld[t] = 0;
        aFree[t] = 0;
    }
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const auto* freeList = Read<const uint32_t*>(aManager, kMgrFree);
    const uint32_t freeCount = Read<uint32_t>(aManager, kMgrFreeCount);
    const uint32_t textureCount = Read<uint32_t>(aManager, kMgrTextureCount);
    if (!textures || !freeList || textureCount > 8192)
    {
        return;
    }
    thread_local std::vector<uint8_t> isFree;
    isFree.assign(textureCount, 0);
    for (uint32_t i = 0; i < freeCount; ++i)
    {
        if (freeList[i] < textureCount)
        {
            isFree[freeList[i]] = 1;
        }
    }
    for (uint32_t i = 0; i < textureCount; ++i)
    {
        const uint32_t t = (std::min)(TexTier(textures, i), static_cast<uint32_t>(kTiers - 1));
        if (!isFree[i])
        {
            ++aHeld[t];
        }
        else if (!g_tileReady)
        {
            ++aFree[t];
        }
    }
    if (!g_tileReady)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_tileMutex);
    for (uint32_t i = 0; i < textureCount && i < g_tileIsPage.size(); ++i)
    {
        if (isFree[i] && !g_tileIsPage[i] && TexTier(textures, i) == 0)
        {
            ++aFree[0];
        }
    }
    for (uint32_t t = 0; t < kTileLevels && t < kTiers; ++t)
    {
        uint64_t n = 0;
        for (uint32_t l = 0; l <= t; ++l)
        {
            n += static_cast<uint64_t>(g_tileFree[l].size()) << (2 * (t - l));
        }
        aFree[t] += static_cast<uint32_t>((std::min)(n, static_cast<uint64_t>(65535)));
    }
}

using InitializeFn = void (*)(void*);
InitializeFn g_initializeOriginal = nullptr;

// Initialize builds one texture per tier count; the counts are written first. Every texture below 2048 px is then a
// rectangle in the shared page, and the page's packer gives a texture that does not fit a default rectangle without
// a word, so the rectangles are checked afterwards.
void InitializeDetour(void* aManager)
{
    Cost cost(kCostInitialize);
    auto* tiers = Read<uint8_t*>(aManager, kMgrTiers);
    const uint32_t tierCount = Read<uint32_t>(aManager, kMgrTierCount);
    bool shaped = tiers && tierCount == kLowestTier + 1;
    for (uint32_t t = 0; shaped && t < tierCount; ++t)
    {
        shaped = Read<float>(tiers + t * kTierStride, kTierSize) == static_cast<float>(kTopSize >> t);
    }
    if (shaped)
    {
        // Under the tile budget a page record takes any size at pick, so the smallest tier carries the extra records.
        uint32_t pageRecords = 0;
        for (uint32_t t = 1; t < tierCount; ++t)
        {
            pageRecords += g_poolCounts[t];
        }
        const uint32_t extra = g_tileBudget && pageRecords < kTileRecords ? kTileRecords - pageRecords : 0;
        for (uint32_t t = 0; t < tierCount; ++t)
        {
            *reinterpret_cast<uint32_t*>(tiers + t * kTierStride + kTierCount) =
                g_poolCounts[t] + (t == tierCount - 1 ? extra : 0);
        }
    }
    else
    {
        Log(Fmt("pool: %u tiers not 2048 to 32 px, counts left as the game sets them", tierCount));
    }
    Orig(g_initializeOriginal, aManager);
    LogPool(aManager, "built");
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const uint32_t count = Read<uint32_t>(aManager, kMgrTextureCount);
    std::unordered_map<const void*, uint32_t> objects;
    for (uint32_t i = 0; textures && i < count; ++i)
    {
        ++objects[Read<const void*>(textures + i * kTexStride, kTexObject)];
    }
    const void* page = nullptr;
    uint32_t inPage = 0;
    for (const auto& [object, n] : objects)
    {
        if (n > inPage)
        {
            page = object;
            inPage = n;
        }
    }
    if (g_tileBudget)
    {
        TileSetUp(aManager, page);
    }
    struct Rect
    {
        float u0, v0, u1, v1;
        uint32_t tier;
    };
    std::vector<Rect> rects;
    uint32_t wrongSize = 0;
    for (uint32_t i = 0; textures && i < count; ++i)
    {
        const uint8_t* entry = textures + i * kTexStride;
        if (Read<const void*>(entry, kTexObject) != page)
        {
            continue;
        }
        Rect r{Read<float>(entry, kTexRect), Read<float>(entry, kTexRect + 4), Read<float>(entry, kTexRect + 8),
               Read<float>(entry, kTexRect + 12), Read<uint32_t>(entry, kTexTier)};
        const float edge = static_cast<float>(kTopSize >> (std::min)(r.tier, kLowestTier));
        if (std::fabs((r.u1 - r.u0) * g_pageW - edge) > 0.5f || std::fabs((r.v1 - r.v0) * g_pageH - edge) > 0.5f)
        {
            ++wrongSize;
        }
        rects.push_back(r);
    }
    uint32_t overlaps = 0;
    for (size_t i = 0; i < rects.size(); ++i)
    {
        for (size_t j = i + 1; j < rects.size(); ++j)
        {
            const Rect& a = rects[i];
            const Rect& b = rects[j];
            overlaps += a.u0 < b.u1 - 1e-6f && b.u0 < a.u1 - 1e-6f && a.v0 < b.v1 - 1e-6f && b.v0 < a.v1 - 1e-6f ? 1 : 0;
        }
    }
    Log(Fmt("pool check: %u textures, %zu objects, %u in the shared page; %u rectangles not their size, %u overlapping "
            "pairs%s",
            count, objects.size(), inPage, wrongSize, overlaps,
            g_tileReady                ? " (tile budget: these rectangles are replaced at each pick)"
            : wrongSize || overlaps    ? ": THE PAGE DID NOT HOLD THE PLAN, textures share pixels"
                                       : ""));
}

using DrawJobFn = void (*)(void*, void*);
DrawJobFn g_drawJobOriginal = nullptr;

void DrawJobDetour(void* aJob, void* aBuilder)
{
    if (!g_diagnostics)
    {
        g_drawJobOriginal(aJob, aBuilder);
        return;
    }
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    g_drawJobOriginal(aJob, aBuilder);
    QueryPerformanceCounter(&b);
    static const uint64_t ticksPerMs = []
    {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<uint64_t>(f.QuadPart / 1000);
    }();
    const uint64_t took = static_cast<uint64_t>(b.QuadPart - a.QuadPart);
    g_drawJobTicks += took;
    ++g_drawJobs;
    if (took > ticksPerMs)
    {
        ++g_drawJobsOver1Ms;
    }
    uint64_t seen = g_drawJobMaxTicks.load();
    while (took > seen && !g_drawJobMaxTicks.compare_exchange_weak(seen, took))
    {
    }
}

using EffectAcquireFn = int32_t (*)(void*, const float*, bool);
EffectAcquireFn g_effectAcquireOriginal = nullptr;
using EffectAvailableFn = uint32_t (*)(void*);
EffectAvailableFn g_effectAvailableOriginal = nullptr;

int32_t EffectAcquireDetour(void* aPool, const float* aSize, bool aFlag)
{
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress()) - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const bool draws = caller >= kEffectDrawRva && caller < kEffectDrawEndRva;
    const float side = (std::max)(aSize[0], aSize[1]);
    ++g_effectSizes[side <= 512 ? 0 : side <= 1024 ? 1 : side <= 2048 ? 2 : 3];
    bool noneFree = false;
    if (build::Is251()) // the free count has no function of its own there
    {
        const uint32_t free = Read<uint32_t>(aPool, kEffectFreeCount);
        noneFree = free == 0;
        ++g_effectAsked;
        g_effectPoolSize = Read<uint32_t>(aPool, kEffectTextureCount);
        uint32_t least = g_effectLeastFree.load();
        while (free < least && !g_effectLeastFree.compare_exchange_weak(least, free))
        {
        }
    }
    const int32_t index = g_effectAcquireOriginal(aPool, aSize, aFlag);
    if (index < 0 && !draws)
    {
        ++g_effectRoomRefused;
        return index;
    }
    ++(index >= 0 ? g_effectTaken : noneFree ? g_effectNoneFree : g_effectRefused);
    g_effectRefusedHalf += index < 0 && aSize[0] <= 2048 && aSize[1] <= 1024 ? 1 : 0;
    if (index < 0)
    {
        // One line a second while effects go short, so a shortage can be matched to the ad on show.
        static std::atomic<uint64_t> second{0};
        static std::atomic<uint32_t> full{0}, half{0}, smaller{0};
        ++(aSize[0] > 2048 || aSize[1] > 1024 ? full : aSize[0] > 1024 || aSize[1] > 512 ? half : smaller);
        const uint64_t now = GetTickCount64() / 1000;
        if (second.exchange(now) != now)
        {
            const uint32_t f = full.exchange(0), h = half.exchange(0), s = smaller.exchange(0);
            Log(Fmt("effects short since the last such line: %u full-size, %u half-size, %u smaller", f, h, s));
        }
    }
    if (index < 0 && ++g_effectRefusalsSeen % 8000 == 1)
    {
        // Each free texture as width x height : kind, the two things the acquire compares.
        std::string free;
        const auto* list = Read<const uint32_t*>(aPool, 0x10);
        const auto* textures = Read<const uint8_t*>(aPool, 0);
        for (uint32_t i = 0; list && textures && i < (std::min)(Read<uint32_t>(aPool, kEffectFreeCount), 60u); ++i)
        {
            void* texture = Read<void*>(textures, list[i] * 0x10);
            uint16_t size[4] = {};
            using SizeFn = void* (*)(void*, void*);
            Read<SizeFn>(Read<const void*>(texture, 0), 0x178)(texture, size);
            free += Fmt(" %ux%u:%u", size[0], size[1], Read<uint8_t>(texture, 0x5a));
        }
        Log(Fmt("effect texture refused: wants %.0fx%.0f flag %d; free:", aSize[0], aSize[1], aFlag ? 1 : 0) + free);
    }
    return index;
}

uint32_t EffectAvailableDetour(void* aPool)
{
    const uint32_t free = g_effectAvailableOriginal(aPool);
    ++g_effectAsked;
    g_effectNoneFree += free == 0 ? 1 : 0;
    g_effectPoolSize = Read<uint32_t>(aPool, kEffectTextureCount);
    uint32_t least = g_effectLeastFree.load();
    while (free < least && !g_effectLeastFree.compare_exchange_weak(least, free))
    {
    }
    return free;
}

using WantedTierFn = uint32_t (*)(void*, void*, uint64_t);
WantedTierFn g_wantedTierOriginal = nullptr;

// Called by the tick (to compare with the held tier) and by the pick. For the tick, r8 holds the held texture's
// index times the entry stride. Where the tick would ask for a re-pick that PickDetour refuses (an ad or sign out of
// view, or one wanting a texture one size smaller, or two or more smaller while no shrink is possible or its size is
// not needed by another ad), the held tier is
// answered instead, so the tick goes to the growth check, which g_growthCheckPatch answers no.
// The size the tick is told an ad wants: the held one when a re-pick would be refused, so the tick skips the pick.
uint32_t TickWantedTier(void* aManager, const void* req, uint64_t aHeldOffset, uint32_t wanted)
{
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const uint32_t textureCount = Read<uint32_t>(aManager, kMgrTextureCount);
    if (!textures || aHeldOffset % kTexStride != 0 || aHeldOffset / kTexStride >= textureCount)
    {
        return wanted;
    }
    const uint32_t held = TexTier(textures, static_cast<uint32_t>(aHeldOffset / kTexStride));
    if (wanted == held)
    {
        return wanted;
    }
    const bool outOfView = (IsAdInstanceVtable(Read<uintptr_t>(req, 0)) || IsSignInstance(req)) &&
                           Read<uint32_t>(req, kInstanceInViewEarly) == 0;
    const bool skip = outOfView || (wanted > held && (wanted < held + 2 || !g_shrinkTextures ||
                                                      Read<float>(req, kReqCoverage) <= 0.0f || held >= kTiers ||
                                                      GetTickCount64() - g_tierNeededAt[held].load() > kTierNeedMs));
    if (!skip)
    {
        return wanted;
    }
    ++g_repicksSkipped[outOfView ? 0 : 1];
    return held;
}

uint32_t WantedTierDetour(void* aManager, void* aRequester, uint64_t aHeldOffset)
{
    Cost cost(kCostWantedTier);
    const void* req = Read<const void*>(aRequester, 0);
    const uint32_t wanted = WantedTier(aManager, req);
    static const uintptr_t tickReturn = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + kTickWantedReturnRva;
    if (!g_growthCheckPatched || !req || reinterpret_cast<uintptr_t>(_ReturnAddress()) != tickReturn)
    {
        return wanted;
    }
    return TickWantedTier(aManager, req, aHeldOffset, wanted);
}

using TierHasFreeFn = bool (*)(void*, uint32_t);
TierHasFreeFn g_tierHasFreeOriginal = nullptr;

bool TierHasFreeDetour(void* aManager, uint32_t aTier)
{
    Cost cost(kCostTierHasFree);
    if (g_tileReady)
    {
        return TileHasSize(aManager, aTier);
    }
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const auto* freeList = Read<const uint32_t*>(aManager, kMgrFree);
    const uint32_t freeCount = Read<uint32_t>(aManager, kMgrFreeCount);
    const uint32_t textureCount = Read<uint32_t>(aManager, kMgrTextureCount);
    bool free = false;
    // The game's own answer (its index layout) is worked out only for the Diagnostics comparison.
    const bool compare = g_diagnostics;
    bool gameAnswer = !compare;
    const uint64_t first = aTier < 31 ? (1ull << aTier) - 1 : UINT64_MAX;
    const uint64_t last = first == UINT64_MAX ? 0 : 2 * first;
    for (uint32_t i = 0; textures && freeList && i < freeCount && freeCount <= 8192; ++i)
    {
        const uint32_t index = freeList[i];
        if (index < textureCount && TexTier(textures, index) == aTier)
        {
            free = true;
        }
        gameAnswer = gameAnswer || (index >= first && index <= last);
        if (free && gameAnswer)
        {
            break;
        }
    }
    if (compare)
    {
        ++g_tierFreeCalls;
        if (free != gameAnswer)
        {
            ++(free ? g_tierFreeNowYes : g_tierFreeNowNo);
        }
    }
    return free;
}

// 2.51's tick has the wanted size, the growth check and the free-size check inlined in one run of code. The patch calls this in their
// place with the manager, the binding (its first field points to the held texture's index) and the requester. Returns the held size
// for a pick to go ahead, -1 to skip the ad.
int32_t TickStep(void* aManager, const void* const* aBinding, const void* aRequester)
{
    const uint32_t index = *static_cast<const uint32_t*>(*aBinding);
    const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
    const uint32_t held = Read<uint32_t>(textures + index * kTexStride, kTexTier);
    const uint32_t wanted = TickWantedTier(aManager, aRequester, index * kTexStride, WantedTier(aManager, aRequester));
    if (wanted == held)
    {
        return -1;
    }
    const uint32_t apart = wanted > held ? wanted - held : held - wanted;
    return apart == 1 && !TierHasFreeDetour(aManager, wanted) ? -1 : static_cast<int32_t>(held);
}

bool PatchTick251()
{
    constexpr uintptr_t kFrom = 0xd3e4d0, kPickAt = 0xd3e5e7, kSkipAt = 0xd3e65d;
    constexpr uint8_t kExpected[] = {0x48, 0x8b, 0x45, 0x00, 0x8b, 0xfb, 0xf3, 0x0f, 0x10, 0x46, 0x38};
    constexpr uint8_t kPickBytes[] = {0x0f, 0x28, 0x44, 0x24, 0x20, 0x45, 0x8d, 0x45, 0xff};
    constexpr uint8_t kSkipBytes[] = {0x48, 0x8d, 0x4c, 0x24, 0x20, 0xe8};
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (std::memcmp(base + kFrom, kExpected, sizeof(kExpected)) != 0 || std::memcmp(base + kPickAt, kPickBytes, sizeof(kPickBytes)) != 0 ||
        std::memcmp(base + kSkipAt, kSkipBytes, sizeof(kSkipBytes)) != 0)
    {
        Log("texture tick: unexpected bytes, not patched");
        return false;
    }
    uint8_t code[] = {0x49, 0x8b, 0xcf,                   // mov rcx, r15: the manager
                      0x48, 0x8b, 0xd5,                   // mov rdx, rbp: the binding
                      0x4c, 0x8b, 0xc6,                   // mov r8, rsi: the requester
                      0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, TickStep
                      0xff, 0xd0,                         // call rax
                      0x44, 0x8b, 0xe8,                   // mov r13d, eax: the held size, where the pick reads it
                      0x85, 0xc0,                         // test eax, eax
                      0x0f, 0x88, 0, 0, 0, 0,             // js skip
                      0xe9, 0, 0, 0, 0};                  // jmp pick
    const auto step = reinterpret_cast<uintptr_t>(&TickStep);
    const auto skip = static_cast<int32_t>(kSkipAt - (kFrom + 32)), pick = static_cast<int32_t>(kPickAt - (kFrom + 37));
    std::memcpy(code + 11, &step, 8);
    std::memcpy(code + 28, &skip, 4);
    std::memcpy(code + 33, &pick, 4);
    static_assert(sizeof(code) == 37);
    DWORD old = 0;
    if (!VirtualProtect(base + kFrom, sizeof(code), PAGE_EXECUTE_READWRITE, &old))
    {
        return false;
    }
    std::memcpy(base + kFrom, code, sizeof(code));
    VirtualProtect(base + kFrom, sizeof(code), old, &old);
    FlushInstructionCache(GetCurrentProcess(), base + kFrom, sizeof(code));
    Log("texture tick: patched");
    return true;
}

using PickFn = int32_t (*)(void*, void*, uint32_t);
PickFn g_pickOriginal = nullptr;

// The requester arrives as a weak handle: [0] the object, [1] the reference block whose first
// uint32 is the strong count. The object is read only while that count is above zero.
const void* LiveRequester(void* aWeak)
{
    const auto object = Read<const void*>(aWeak, 0);
    const auto block = Read<const uint32_t*>(aWeak, 8);
    if (!object || !block || *block == 0)
    {
        return nullptr;
    }
    return object;
}

std::string FreeTiers(const void* aManager)
{
    const auto freeCount = Read<uint32_t>(aManager, kMgrFreeCount);
    uint32_t heldTier[kTiers] = {};
    uint32_t freeTier[kTiers] = {};
    PoolBySize(aManager, heldTier, freeTier);
    std::string text = Fmt("%u free:", freeCount);
    for (int t = 0; t < kTiers; ++t)
    {
        if (freeTier[t])
        {
            text += Fmt(" t%d=%u", t, freeTier[t]);
        }
    }
    return text;
}

uint32_t TexTier(const uint8_t* aTextures, uint32_t aIndex)
{
    return Read<uint32_t>(aTextures + aIndex * kTexStride, kTexTier);
}

// The game's scan over the free list, as read from 0x1406ff100: textures at or above the wanted size
// are remembered (the last one wins); the first smaller texture ends the scan, and is taken itself
// when nothing adequate came before it. Returns the tier it would hand out, or kTiers for none.
uint32_t SimulateScan(const uint8_t* aTextures, const uint32_t* aFree, uint32_t aCount, uint32_t aWanted,
                      uint32_t aMaxTier)
{
    int best = -1;
    uint32_t bestTier = 0;
    for (uint32_t i = 0; i < aCount; ++i)
    {
        const uint32_t t = TexTier(aTextures, aFree[i]);
        if (t <= aWanted)
        {
            best = static_cast<int>(i);
            bestTier = t;
            continue;
        }
        const uint32_t chosen = best >= 0 ? bestTier : t;
        return chosen <= aMaxTier ? chosen : kTiers;
    }
    return best >= 0 ? bestTier : kTiers;
}

// The texture a correct scan would hand out: the smallest at or above the wanted size, else the
// largest below it, within aMaxTier.
uint32_t BestTier(const uint8_t* aTextures, const uint32_t* aFree, uint32_t aCount, uint32_t aWanted,
                  uint32_t aMaxTier)
{
    uint32_t adequate = kTiers;
    uint32_t smaller = kTiers;
    for (uint32_t i = 0; i < aCount; ++i)
    {
        const uint32_t t = TexTier(aTextures, aFree[i]);
        if (t > aMaxTier)
        {
            continue;
        }
        if (t <= aWanted)
        {
            if (adequate == kTiers || t > adequate)
            {
                adequate = t;
            }
        }
        else if (smaller == kTiers || t < smaller)
        {
            smaller = t;
        }
    }
    return adequate != kTiers ? adequate : smaller;
}

// Insertion sort, largest texture (lowest tier) first. The list holds at most a few hundred entries.
void SortFreeList(const uint8_t* aTextures, uint32_t* aFree, uint32_t aCount)
{
    for (uint32_t i = 1; i < aCount; ++i)
    {
        const uint32_t v = aFree[i];
        const uint32_t t = TexTier(aTextures, v);
        uint32_t j = i;
        while (j > 0 && TexTier(aTextures, aFree[j - 1]) > t)
        {
            aFree[j] = aFree[j - 1];
            --j;
        }
        aFree[j] = v;
    }
}

// Every 20 seconds, from whichever hook runs first.
void MaybeReloadSettings();

void MaybeSummary()
{
    MaybeReloadSettings();
    if (!g_diagnostics)
    {
        return;
    }
    void* manager = g_manager.load();
    const ULONGLONG now = GetTickCount64();
    if (!manager || now - g_lastSummary.load() < kSummaryMs)
    {
        return;
    }
    bool expected = false;
    if (g_summaryBusy.compare_exchange_strong(expected, true))
    {
        g_lastSummary = now;
        LogSummary(manager);
        g_summaryBusy = false;
    }
}

std::atomic<uint64_t> g_totalRefusedInView{0}, g_totalSignsRefusedInView{0}; // this session: ads, street signs
// An in-view ad or sign refused a texture, kept for the next release pass; the latest request per key wins.
void NoteDemand(const void* aKey, uint32_t aWanted, uint32_t aLargestTier, uint8_t aKind, bool aSign)
{
    std::lock_guard<std::mutex> lock(g_demandMutex);
    if (g_demand.size() < 4096)
    {
        g_demand[aKey] = TextureDemand{aWanted, aLargestTier, aKind, aSign};
    }
}

int32_t PickDetour(void* aManager, void* aRequester, uint32_t aMaxTier)
{
    Cost cost(kCostPick);
    // The tick calls the pick for an ad whose held tier differs from its wanted tier, and when the growth re-check fires,
    // with the held tier minus one as the largest allowed (0xFFFFFFFF for a 2048 px holder); AcquireTexture passes 6. The
    // pick checks that limit only on reaching a texture smaller than the wanted size, so a re-pick for an ad that wants
    // its size or smaller hands out whatever is free, and a 2048 px holder gets any size. A re-pick is let through for an
    // in-view ad that needs a bigger texture, and, as a shrink (ShrinkTextures), for one that has wanted a texture two or
    // more sizes smaller for kShrinkHoldMs while a size between the held and the wanted one is free. A shrink never goes
    // below the wanted size: that would only be undone by the next upgrade.
    const bool repick = aMaxTier < kLowestTier || aMaxTier == UINT32_MAX;
    const uint32_t heldTier = aMaxTier + 1;
    uint32_t maxTier = aMaxTier;
    bool blocked = false;
    if (const void* req = repick ? LiveRequester(aRequester) : nullptr)
    {
        const uint32_t wanted = WantedTier(aManager, req);
        bool shrink = false;
        if ((IsAdInstanceVtable(Read<uintptr_t>(req, 0)) || IsSignInstance(req)) &&
            Read<uint32_t>(req, kInstanceInViewEarly) == 0)
        {
            blocked = true;
            ++g_upgradesBlockedOutOfView;
        }
        else if (wanted >= heldTier + 2 && g_shrinkTextures && Read<float>(req, kReqCoverage) > 0.0f)
        {
            const ULONGLONG now = GetTickCount64();
            bool due = false;
            {
                std::lock_guard<std::mutex> lock(g_shrinkMutex);
                // The tick stops asking while a requester cannot shrink, so a wait with a gap starts over.
                auto [it, fresh] = g_shrinkSince.try_emplace(req, ShrinkWait{now, now});
                if (!fresh && now - it->second.seen > kShrinkGapMs)
                {
                    it->second.since = now;
                }
                it->second.seen = now;
                due = !fresh && now - it->second.since >= kShrinkHoldMs;
                if (g_shrinkSince.size() > 4096)
                {
                    g_shrinkSince.clear();
                }
            }
            if (due && (heldTier >= kTiers || now - g_tierNeededAt[heldTier].load() > kTierNeedMs))
            {
                due = false;
                ++g_shrinkNotNeeded;
            }
            if (due)
            {
                const auto* textures = Read<const uint8_t*>(aManager, kMgrTextures);
                const auto* freeList = Read<const uint32_t*>(aManager, kMgrFree);
                const uint32_t freeCount = Read<uint32_t>(aManager, kMgrFreeCount);
                const uint32_t textureCount = Read<uint32_t>(aManager, kMgrTextureCount);
                for (uint32_t t = heldTier + 1; g_tileReady && t <= wanted && t < kTiers && !shrink; ++t)
                {
                    shrink = TileHasSize(aManager, t);
                }
                for (uint32_t i = 0; !g_tileReady && textures && freeList && i < freeCount && !shrink; ++i)
                {
                    const uint32_t t = freeList[i] < textureCount ? TexTier(textures, freeList[i]) : kTiers;
                    shrink = t > heldTier && t <= wanted;
                }
                ++(shrink ? g_shrinkTries : g_shrinkNoneBetween);
                if (shrink)
                {
                    std::lock_guard<std::mutex> lock(g_shrinkMutex);
                    g_shrinkSince.erase(req);
                }
            }
        }
        else
        {
            std::lock_guard<std::mutex> lock(g_shrinkMutex);
            g_shrinkSince.erase(req);
        }
        if (!blocked && shrink)
        {
            maxTier = wanted;
        }
        else if (!blocked && wanted >= heldTier)
        {
            blocked = true;
            ++g_upgradesBlockedNoNeed;
        }
        if (blocked && g_diagnostics)
        {
            const bool inView = Read<uint32_t>(req, kInstanceInViewEarly) != 0 ||
                                !(IsAdInstanceVtable(Read<uintptr_t>(req, 0)) || IsSignInstance(req));
            ++g_refusedRepickBy[inView ? 1 : 0][wanted < heldTier ? 0 : wanted == heldTier ? 1 : 2];
            std::lock_guard<std::mutex> lock(g_refusedRepickMutex);
            if (g_refusedRepickers.size() < 8192)
            {
                g_refusedRepickers.insert(req);
            }
        }
    }
    // The free list is sorted only for a pick that goes ahead: most re-picks are refused above.
    if (!blocked)
    {
        const void* req = LiveRequester(aRequester);
        const auto textures = Read<const uint8_t*>(aManager, kMgrTextures);
        auto* freeList = Read<uint32_t*>(aManager, kMgrFree);
        const auto freeCount = Read<uint32_t>(aManager, kMgrFreeCount);
        if (!g_tileReady && g_diagnostics && req && textures && freeList && freeCount > 1)
        {
            const uint32_t wanted = WantedTier(aManager, req);
            const uint32_t scan = SimulateScan(textures, freeList, freeCount, wanted, aMaxTier);
            const uint32_t best = BestTier(textures, freeList, freeCount, wanted, aMaxTier);
            // An ad already holding a larger texture than it wants also arrives here with a cap below
            // its wanted tier; that request cannot succeed either way and is not counted.
            if (scan != best && wanted <= aMaxTier)
            {
                ++g_scanMisses;
                ++g_totalScanMisses;
                if (g_diagnostics && g_missLines.fetch_add(1) < 20)
                {
                    Log(Fmt("scan miss: %s, wanted tier %u, allowed up to %u: unsorted list gives %s, best free is "
                            "tier %u",
                            aMaxTier >= kLowestTier ? "first pick" : "upgrade", wanted, aMaxTier,
                            scan == kTiers ? "nothing" : Fmt("tier %u", scan).c_str(), best));
                }
            }
        }
        if (!g_tileReady && req && textures && freeList && freeCount > 1)
        {
            SortFreeList(textures, freeList, freeCount);
        }
    }
    const int32_t result = blocked     ? -1
                           : g_tileReady ? TilePick(aManager, LiveRequester(aRequester), maxTier)
                                         : Orig(g_pickOriginal, aManager, aRequester, maxTier);
    if (maxTier != aMaxTier && result >= 0)
    {
        ++g_shrunk;
    }
    const int path = repick ? 1 : 0;

    const void* requester = LiveRequester(aRequester);
    const ReqClass pickClass = ClassOf(requester);
    if (requester)
    {
        const uint32_t wanted = WantedTier(aManager, requester);
        uint32_t got = kTiers - 1;
        if (result >= 0 && static_cast<uint32_t>(result) < Read<uint32_t>(aManager, kMgrTextureCount))
        {
            const auto textures = Read<const uint8_t*>(aManager, kMgrTextures);
            got = Read<uint32_t>(textures + result * kTexStride, kTexTier);
        }
        const uint32_t w = wanted < kTiers ? wanted : kTiers - 2;
        const uint32_t g = got < kTiers ? got : kTiers - 1;
        if (g_diagnostics && pickClass == kClassScreen)
        {
            const int32_t gotTier = g == kTiers - 1 ? -1 : static_cast<int32_t>(g);
            {
                std::lock_guard<std::mutex> lock(g_screenPickMutex);
                if (g_screenPicks.size() > 512)
                {
                    g_screenPicks.clear();
                }
                ScreenPick& sp = g_screenPicks[requester];
                sp = ScreenPick{GetTickCount64(), sp.calls + 1, aMaxTier, w, gotTier, static_cast<uint8_t>(blocked ? 1 : 0)};
            }
            if (g_screenPickLines.fetch_add(1) < kMaxScreenPickLines)
            {
                Log(Fmt("screen pick: %p coverage %.3f%%, wanted %u px, %s, %s: %s", requester,
                        Read<float>(requester, kReqCoverage), kTopSize >> w, PickLimitText(aMaxTier).c_str(),
                        repick ? "re-pick" : "first pick",
                        blocked ? "refused by the plugin"
                        : gotTier < 0 ? "no texture"
                                      : Fmt("got %u px", kTopSize >> gotTier).c_str()));
            }
        }

        if (!blocked)
        {
            ++g_picks[path][w][g];
            ++g_totalPicks;
        }
        ++(blocked ? g_pickBlocked : g == kTiers - 1 ? g_pickNoTexture : g_pickGot)[pickClass];
        // The last pick per requester feeds only the quality sample, which looks at ads in view: a pick this hook refused
        // (out of view, or no bigger size needed) does not count the free sizes.
        if (g_diagnostics)
        {
            LastPick last{GetTickCount64(), aMaxTier, w, g, {}};
            if (g == kTiers - 1 && !blocked)
            {
                uint32_t heldTier[kTiers] = {};
                uint32_t freeTier[kTiers] = {};
                PoolBySize(aManager, heldTier, freeTier);
                for (uint32_t t = 0; t < kTiers; ++t)
                {
                    last.freeTier[t] = freeTier[t];
                }
            }
            std::lock_guard<std::mutex> lock(g_lastPickMutex);
            if (g_lastPick.size() > 8192)
            {
                g_lastPick.clear();
            }
            g_lastPick[requester] = last;
        }
        // An upgrade allowed only tiers above the held one; a request for a smaller tier there cannot succeed and is
        // not a need. A pick this hook refused is counted under "re-picks refused" only.
        if (!blocked && g == kTiers - 1)
        {
            if (repick && w >= heldTier)
            {
                ++g_refusedShrink;
            }
            else if (!IsAdInstanceVtable(Read<uintptr_t>(requester, 0)) && !IsSignInstance(requester))
            {
                ++g_refusedNotAd;
                if (IsScreenInstance(requester))
                {
                    ++g_refusedScreen;
                    g_refusedScreenWanted = w;
                }
            }
            else if (Read<uint32_t>(requester, kInstanceInViewEarly) == 0)
            {
                ++g_refusedOutOfView;
            }
            else
            {
                NoteDemand(requester, w, (std::min)(aMaxTier, kLowestTier), static_cast<uint8_t>(path),
                           IsSignInstance(requester));
                ++g_pickDemand[pickClass];
            }
        }
        if (!blocked && g == kTiers - 1)
        {
            ++g_totalFails;
            if (g_diagnostics && g_failLines.fetch_add(1) < 30)
            {
                Log(Fmt("no texture: %s, coverage %.4f, wanted %u px, %s; %s", path == 0 ? "first pick" : "upgrade",
                        Read<float>(requester, kReqCoverage), kTopSize >> w, PickLimitText(maxTier).c_str(),
                        FreeTiers(aManager).c_str()));
            }
        }
        else if (g > w)
        {
            ++g_totalDowngrades;
        }
        if (g_diagnostics && g != w && g != kTiers - 1 && g_eventLines.fetch_add(1) < 40)
        {
            Log(Fmt("pick: coverage %.4f wanted tier %u, got %s", Read<float>(requester, kReqCoverage), w,
                    g == kTiers - 1 ? "no texture" : Fmt("tier %u", g).c_str()));
        }
    }

    if (!g_manager.exchange(aManager))
    {
        g_lastSummary = GetTickCount64();
        LogPool(aManager, "first pick");
    }
    MaybeSummary();
    return result;
}

using AcquireFn = bool (*)(void*, void*);
AcquireFn g_acquireOriginal = nullptr;

bool AcquireDetour(void* aManager, void* aRequester)
{
    Cost cost(kCostAcquire);
    const bool ok = Orig(g_acquireOriginal, aManager, aRequester);
    ++(ok ? g_acquireOk : g_acquireFail);
    if (const void* requester = LiveRequester(aRequester))
    {
        NoteSpawnStep(requester, ok ? 1 : -1);
    }
    return ok;
}

using SetRtFn = void (*)(void*, void*);
SetRtFn g_setRtDynamicOriginal = nullptr;
SetRtFn g_setRtTextureOriginal = nullptr;
std::atomic<uint32_t> g_watchLines{0};

// Watch lines that repeat every frame for an animated ad (a redraw asked, a draw popped, the same texture bound) are
// logged at most once a second per (object, kind); a different kind, a new texture included, logs at once.
std::mutex g_watchRepeatMutex;
std::unordered_map<uint64_t, ULONGLONG> g_watchRepeat;
bool WatchRepeatDue(const void* aObject, uintptr_t aKind)
{
    const uint64_t key = reinterpret_cast<uintptr_t>(aObject) * 0x9E3779B97F4A7C15ull ^ aKind;
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_watchRepeatMutex);
    if (g_watchRepeat.size() > 4096)
    {
        g_watchRepeat.clear();
    }
    ULONGLONG& last = g_watchRepeat[key];
    if (last != 0 && now - last < 1000)
    {
        return false;
    }
    last = now;
    return true;
}

void WatchSetRt(void* aWrapper, void* aTexture, const char* aKind, void* aCaller)
{
    if (g_watchRadius <= 0)
    {
        return;
    }
    const auto block = Read<const uint32_t*>(aWrapper, kWrapperNodeRef);
    const auto node = Read<const uint8_t*>(aWrapper, kWrapperNode);
    if (!node || !block || *block == 0)
    {
        return;
    }
    const float x = Read<float>(node, kNodePosition), y = Read<float>(node, kNodePosition + 4),
                z = Read<float>(node, kNodePosition + 8);
    const float dx = x - g_watch[0], dy = y - g_watch[1], dz = z - g_watch[2];
    if (dx * dx + dy * dy + dz * dz > g_watchRadius * g_watchRadius)
    {
        return;
    }
    if (WatchRepeatDue(aWrapper, reinterpret_cast<uintptr_t>(aTexture) ^ reinterpret_cast<uintptr_t>(aKind)) &&
        g_watchLines.fetch_add(1) < 2000)
    {
        const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        Log(Fmt("watch: node %p (%.1f, %.1f, %.1f) %s -> %p, coverage %.3f, from rva 0x%llx", node, x, y, z, aKind, aTexture,
                Read<float>(aWrapper, kWrapperCoverage),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(aCaller) - base)));
    }
}

void SetRtDynamicDetour(void* aWrapper, void* aTexture)
{
    Cost cost(kCostSetRtDynamic);
    NoteLive(aWrapper);
    WatchSetRt(aWrapper, aTexture, "live texture", _ReturnAddress());
    Orig(g_setRtDynamicOriginal, aWrapper, aTexture);
}

void SetRtTextureDetour(void* aWrapper, void* aTexture)
{
    Cost cost(kCostSetRtTexture);
    WatchSetRt(aWrapper, aTexture, "static texture", _ReturnAddress());
    Orig(g_setRtTextureOriginal, aWrapper, aTexture);
}

using VisibilityFn = uint8_t (*)(void*);
VisibilityFn g_visibilityOriginal = nullptr;

struct WatchState
{
    int inFrustum = -1;
    int answer = -1;
};
std::mutex g_watchMutex;
std::unordered_map<const void*, WatchState> g_watchStates;

// True when this node's value differs from the last one logged for it.
bool WatchChanged(const void* aNode, int WatchState::*aField, int aValue)
{
    std::lock_guard<std::mutex> lock(g_watchMutex);
    int& last = g_watchStates[aNode].*aField;
    if (last == aValue)
    {
        return false;
    }
    last = aValue;
    return true;
}

bool IsWatched(const uint8_t* aNode)
{
    if (g_watchRadius <= 0)
    {
        return false;
    }
    const float dx = Read<float>(aNode, kNodePosition) - g_watch[0];
    const float dy = Read<float>(aNode, kNodePosition + 4) - g_watch[1];
    const float dz = Read<float>(aNode, kNodePosition + 8) - g_watch[2];
    return dx * dx + dy * dy + dz * dz <= g_watchRadius * g_watchRadius;
}

bool IsWatchedInstance(const uint8_t* aInstance);
// Diagnostics: a watch line for a watched instance's step in the texture swap and redraw chain.
void WatchStep(const void* aInstance, const char* aStep)
{
    if (g_watchRadius > 0 && aInstance && IsWatchedInstance(static_cast<const uint8_t*>(aInstance)) &&
        WatchRepeatDue(aInstance, reinterpret_cast<uintptr_t>(aStep)) && g_watchLines.fetch_add(1) < 2000)
    {
        Log(Fmt("watch: instance %p %s", aInstance, aStep));
    }
}

std::atomic<bool> g_sceneLogged{false};
std::mutex g_queryMutex;
std::unordered_map<uint32_t, int> g_watchedQueries; // query id -> last logged state
std::atomic<bool> g_anyWatched{false};               // set with the first watched query: until then no lock is taken
std::unordered_map<uint32_t, bool> g_queryLastMove;  // watched query id -> whether its last box move was accepted
thread_local bool t_inAdVisibility = false;

bool WatchedQuery(uint32_t aId, int aState)
{
    std::lock_guard<std::mutex> lock(g_queryMutex);
    auto it = g_watchedQueries.find(aId);
    if (it == g_watchedQueries.end() || it->second == aState)
    {
        return false;
    }
    it->second = aState;
    return true;
}

using QobIsVisibleFn = bool (*)(void*, uint32_t);
QobIsVisibleFn g_qobIsVisibleOriginal = nullptr;

// The renderer asks this for every query box in the game, thousands a frame on several threads: anything other than an
// ad's own visibility test goes straight to the game, untimed and uncounted.
bool QobIsVisibleDetour(void* aQob, uint32_t aId)
{
    const bool watching = g_anyWatched.load(std::memory_order_relaxed);
    if (!t_inAdVisibility && !watching)
    {
        return g_qobIsVisibleOriginal(aQob, aId);
    }
    Cost cost(kCostQobIsVisible);
    const bool seen = Orig(g_qobIsVisibleOriginal, aQob, aId);
    if (aId != 0xffffffff)
    {
        const uint32_t word = aId & 0xffff;
        const bool pending = (Read<uint64_t>(aQob, kQobPendingBits + (word >> 6) * 8) >> (word & 63)) & 1;
        const int state = pending ? 0 : (seen ? 2 : 1);
        if (t_inAdVisibility)
        {
            ++(state == 0 ? g_qobAdPending : state == 1 ? g_qobAdCulled : g_qobAdSeen);
        }
        if (watching && WatchedQuery(aId, state) && g_watchLines.fetch_add(1) < 2000)
        {
            Log(Fmt("watch: query %u is %s", aId, state == 0 ? "pending (never placed)" : state == 1 ? "culled" : "seen"));
        }
    }
    return seen;
}


using Fn2 = void (*)(void*, void*);
using Fn3 = void (*)(void*, void*, void*);
Fn3 g_doCullOriginal = nullptr;
Fn2 g_cullJobOriginal = nullptr;
using Fn1 = void (*)(void*);
Fn1 g_swapOriginal = nullptr;
Fn2 g_pendingOriginal = nullptr;

void DoCullDetour(void* a, void* b, void* c)
{
    Cost cost(kCostDoCull);
    ++g_doCullCalls;
    ++g_costPasses;
    Orig(g_doCullOriginal, a, b, c);
}
void CullJobDetour(void* a, void* b)
{
    Cost cost(kCostCullJob);
    ++g_cullJobCalls;
    ++g_trCull;
    const auto* job = static_cast<const uint8_t*>(a);
    g_camPos[0] = Read<float>(job, 0x20);
    g_camPos[1] = Read<float>(job, 0x24);
    g_camPos[2] = Read<float>(job, 0x28);
    g_cullScale = Read<float>(job, 0x30);
    Orig(g_cullJobOriginal, a, b);
}
void SwapDetour(void* aQob)
{
    Cost cost(kCostSwap);
    ++g_swapCalls;
    ++g_trSwaps;
    g_qob = aQob;
    const bool ready = Read<uint32_t>(aQob, kQobResultsReady) == 1;
    Orig(g_swapOriginal, aQob);
    if (ready)
    {
        ++g_swapResets;
        ++g_trResets;
    }
}
void PendingDetour(void* aQob, void* aScene)
{
    Cost cost(kCostPending);
    ++g_pendingCalls;
    Orig(g_pendingOriginal, aQob, aScene);
}

thread_local int t_adBoxMove = 0; // -1 none, 0 refused, 1 accepted

using UpdateVisBoxFn = void (*)(void*, const float*);
UpdateVisBoxFn g_updateVisBoxOriginal = nullptr;

// When the renderer refuses the move, clear the valid bit so the next visibility test pushes the
// box again, instead of leaving it where it was created.
// What became of the ad node's last ask to move its query box.
void NoteBoxMove(void* aNode)
{
    if (t_adBoxMove == 1)
    {
        ++g_trAccepted;
    }
    if (t_adBoxMove == 0)
    {
        ++g_trRefused;
        const ULONGLONG now = GetTickCount64();
        if (now > g_traceUntil.load() + 3000)
        {
            for (auto* c : {&g_trRefused, &g_trAccepted, &g_trSwaps, &g_trResets, &g_trCull, &g_trInView, &g_trLive,
                            &g_trFrames, &g_trCounterMax})
            {
                c->store(0);
            }
            g_traceStart = now;
            g_traceNext = now + 100;
            g_traceUntil = now + 10000;
        }
    }
    if (t_adBoxMove == 0 && g_retryRefusedBoxes)
    {
        auto* flags = static_cast<uint8_t*>(aNode) + kNodeQueryFlags;
        *flags = static_cast<uint8_t>(*flags & ~1u);
        ++g_boxRetries;
        ++g_totalBoxRetries;
    }
    t_adBoxMove = -1;
}

void UpdateVisBoxDetour(void* aNode, const float* aBox)
{
    Cost cost(kCostUpdateVisBox);
    t_adBoxMove = -1;
    Orig(g_updateVisBoxOriginal, aNode, aBox);
    NoteBoxMove(aNode);
}

using ComponentUpdateVisBoxFn = void (*)(void*, const float*);
ComponentUpdateVisBoxFn g_componentUpdateVisBoxOriginal = nullptr;

// Counts component box moves by the renderer's answer.
void ComponentUpdateVisBoxDetour(void* aComponent, const float* aBox)
{
    Cost cost(kCostUpdateVisBox);
    t_adBoxMove = -1;
    Orig(g_componentUpdateVisBoxOriginal, aComponent, aBox);
    if (t_adBoxMove == 1)
    {
        ++g_compBoxAccepted;
    }
    else if (t_adBoxMove == 0)
    {
        ++g_compBoxRefused;
    }
    else
    {
        ++g_compBoxNoAnswer;
    }
    t_adBoxMove = -1;
}

using QobUpdateFn = bool (*)(void*, uint32_t, const float*);
QobUpdateFn g_qobUpdateOriginal = nullptr;

// The renderer calls this for every query box that moves, thousands a frame: only t_adBoxMove is needed (the refused-box
// retry reads it); the busiest-frame counter needs Diagnostics and the watch lock a watched query.
bool QobUpdateDetour(void* aQob, uint32_t aId, const float* aBox)
{
    Cost cost(kCostQobUpdate);
    // On 2.51 this is the scene, which holds the query boxes inside it.
    const uint32_t before = Read<uint32_t>(aQob, build::Is251() ? kSceneUpdatesThisFrame251 : kQobUpdatesThisFrame);
    if (build::Is251()) // Swap, which notes it on 2.5, has no function of its own there
    {
        g_qob.store(aQob, std::memory_order_relaxed);
    }
    if (g_diagnostics && before > g_trCounterMax.load(std::memory_order_relaxed))
    {
        for (uint32_t seen = g_trCounterMax.load(); before > seen && !g_trCounterMax.compare_exchange_weak(seen, before);)
        {
        }
    }
    const bool ok = Orig(g_qobUpdateOriginal, aQob, aId, aBox);
    t_adBoxMove = ok ? 1 : 0;
    if (!g_anyWatched.load(std::memory_order_relaxed))
    {
        return ok;
    }
    // A watched query's box moves are logged when accepted turns to refused or back, not every frame.
    bool watched = false;
    {
        std::lock_guard<std::mutex> lock(g_queryMutex);
        if (g_watchedQueries.count(aId) != 0)
        {
            auto [last, fresh] = g_queryLastMove.try_emplace(aId, ok);
            watched = fresh || last->second != ok;
            last->second = ok;
        }
    }
    if (watched && g_watchLines.fetch_add(1) < 2000)
    {
        Log(Fmt("watch: query %u box update %s (%u updates already this frame): (%.1f %.1f %.1f)-(%.1f %.1f %.1f)",
                aId, ok ? "accepted" : "refused", before, aBox[0], aBox[1], aBox[2], aBox[4], aBox[5], aBox[6]));
    }
    return ok;
}

// One time: the render scene's visibility-query functions, by RVA, so they can be read in the exe.
void LogSceneQueryFunctions(const uint8_t* aNode)
{
    bool expected = false;
    if (!g_sceneLogged.compare_exchange_strong(expected, true))
    {
        return;
    }
    const auto holder = Read<const uint8_t*>(aNode, 0x78);
    const auto world = holder ? Read<const uint8_t*>(holder, 0) : nullptr;
    const auto scene = world ? Read<const uint8_t*>(world, 0xA0) : nullptr;
    if (!scene)
    {
        Log("render scene not reachable from an ad node");
        return;
    }
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto vtable = Read<const uintptr_t*>(scene, 0);
    Log(Fmt("render scene vtable rva 0x%llx: register (+0x20) 0x%llx, move box (+0x30) 0x%llx, seen? (+0x38) 0x%llx",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vtable) - base),
            static_cast<unsigned long long>(vtable[4] - base), static_cast<unsigned long long>(vtable[6] - base),
            static_cast<unsigned long long>(vtable[7] - base)));
}

uint8_t VisibilityDetour(void* aNode)
{
    Cost cost(kCostVisibility);
    LogSceneQueryFunctions(static_cast<const uint8_t*>(aNode));
    if (IsWatched(static_cast<const uint8_t*>(aNode)))
    {
        std::lock_guard<std::mutex> lock(g_queryMutex);
        g_watchedQueries.emplace(Read<uint32_t>(aNode, kNodeQueryId), -1);
        g_anyWatched = true;
    }
    t_inAdVisibility = true;
    t_adBoxMove = -1;
    const uint8_t answer = Orig(g_visibilityOriginal, aNode);
    t_inAdVisibility = false;
    if (build::Is251()) // the box is moved in here, not in a function of its own
    {
        NoteBoxMove(aNode);
        ++(answer == 0 ? g_qobAdPending : answer == 2 ? g_qobAdCulled : g_qobAdSeen);
    }
    ++(answer == 2 ? g_hiddenAnswers : g_visibleAnswers);
    const auto* node = static_cast<const uint8_t*>(aNode);
    if (IsWatched(node))
    {
        if (WatchChanged(aNode, &WatchState::answer, answer) && g_watchLines.fetch_add(1) < 2000)
        {
            Log(Fmt("watch: node (%.1f, %.1f, %.1f) occlusion answer %u%s, query id %d, flags 0x%02x, pushed box "
                    "(%.1f %.1f %.1f)-(%.1f %.1f %.1f)",
                    Read<float>(node, kNodePosition), Read<float>(node, kNodePosition + 4),
                    Read<float>(node, kNodePosition + 8), answer, answer == 2 && g_ignoreOcclusion ? " (ignored)" : "",
                    Read<int32_t>(node, kNodeQueryId), Read<uint8_t>(node, kNodeQueryFlags),
                    Read<float>(node, kNodeQueryBox), Read<float>(node, kNodeQueryBox + 4),
                    Read<float>(node, kNodeQueryBox + 8), Read<float>(node, kNodeQueryBox + 16),
                    Read<float>(node, kNodeQueryBox + 20), Read<float>(node, kNodeQueryBox + 24)));
        }
    }
    return answer == 2 && g_ignoreOcclusion ? 0 : answer;
}

// The game's own box test for an ad with no occlusion answer compares the mesh's LOCAL box with
// world-space planes, so it never passes. This one moves the box into the world first.
bool WorldBoxInFrustum(uint8_t* aNode, const void* aFrustum)
{
    alignas(16) float box[8] = {};
    NodeMeshBox(aNode, box);
    const float px = Read<float>(aNode, kNodePosition), py = Read<float>(aNode, kNodePosition + 4),
                pz = Read<float>(aNode, kNodePosition + 8);
    const float qi = Read<float>(aNode, kNodeOrientation), qj = Read<float>(aNode, kNodeOrientation + 4),
                qk = Read<float>(aNode, kNodeOrientation + 8), qr = Read<float>(aNode, kNodeOrientation + 12);
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (int c = 0; c < 8; ++c)
    {
        const float x = (c & 1) ? box[4] : box[0];
        const float y = (c & 2) ? box[5] : box[1];
        const float z = (c & 4) ? box[6] : box[2];
        // v' = v + 2*r*(q x v) + 2*(q x (q x v))
        const float tx = 2 * (qj * z - qk * y), ty = 2 * (qk * x - qi * z), tz = 2 * (qi * y - qj * x);
        const float w[3] = {x + qr * tx + (qj * tz - qk * ty) + px, y + qr * ty + (qk * tx - qi * tz) + py,
                            z + qr * tz + (qi * ty - qj * tx) + pz};
        for (int a = 0; a < 3; ++a)
        {
            lo[a] = w[a] < lo[a] ? w[a] : lo[a];
            hi[a] = w[a] > hi[a] ? w[a] : hi[a];
        }
    }
    const auto* planes = static_cast<const float*>(aFrustum);
    for (int p = 0; p < kFrustumPlanes; ++p)
    {
        const float* n = planes + p * 4;
        const float reach = n[0] * (n[0] >= 0 ? hi[0] : lo[0]) + n[1] * (n[1] >= 0 ? hi[1] : lo[1]) +
                          n[2] * (n[2] >= 0 ? hi[2] : lo[2]) + n[3];
        if (reach < 0)
        {
            return false;
        }
    }
    return true;
}

// Distance from the camera to a node, or a negative value before the first cull pass has reported the camera.
float CameraDistance(const uint8_t* aNode)
{
    if (g_cullScale.load() <= 0)
    {
        return -1.0f;
    }
    const float dx = Read<float>(aNode, kNodePosition) - g_camPos[0];
    const float dy = Read<float>(aNode, kNodePosition + 4) - g_camPos[1];
    const float dz = Read<float>(aNode, kNodePosition + 8) - g_camPos[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Distance from the camera to the nearest of an ad instance's boards, or a negative value when none has a readable
// position. A node board's position is on its node. A component board (an ad on an entity, such as the H10 elevator
// screens) has its position in entIPlacedComponent::worldTransform (+0xE0), three 17-bit fixed-point int32s; its
// localTransform (+0xC0) is relative to the entity.
constexpr size_t kComponentLocalTransform = 0xC0;
constexpr size_t kComponentWorldTransform = 0xE0;
const build::Address kAdComponentVtableRvaEarly{0x304d270, 0x46d7598};
// Whether every board of a live instance has unloaded: each wrapper's weak handle to its node or component is dead.
bool BoardsGone(const uint8_t* aInstance)
{
    const auto* list = Read<const uint8_t*>(aInstance, kInstanceWrappersEarly);
    const uint32_t count = list ? Read<uint32_t>(aInstance, kInstanceWrapperCountEarly) : 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const void* wrapper = Read<const void*>(list + i * 0x10, 0);
        const auto* block = wrapper ? Read<const uint32_t*>(wrapper, kWrapperNodeRef) : nullptr;
        if (block && *block != 0)
        {
            return false;
        }
    }
    return true;
}

// An instance whose boards have all unloaded counts as the farthest, so it gives its texture up first.
constexpr float kBoardsGoneDistance = 1e9f;
float InstanceDistance(const uint8_t* aInstance)
{
    if (g_cullScale.load() <= 0)
    {
        return -1.0f;
    }
    const auto* list = Read<const uint8_t*>(aInstance, kInstanceWrappersEarly);
    const uint32_t count = Read<uint32_t>(aInstance, kInstanceWrapperCountEarly);
    if (!list || count == 0 || count > 64)
    {
        ++g_distUnknown;
        return -1.0f;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    float best = -1.0f;
    for (uint32_t i = 0; i < count; ++i)
    {
        const void* wrapper = Read<const void*>(list + i * 0x10, 0);
        if (!wrapper)
        {
            continue;
        }
        const auto block = Read<const uint32_t*>(wrapper, kWrapperNodeRef);
        const auto* target = Read<const uint8_t*>(wrapper, kWrapperNode);
        if (!target || !block || *block == 0)
        {
            continue;
        }
        const uintptr_t vtable = Read<uintptr_t>(wrapper, 0);
        const uintptr_t targetVtable = Read<uintptr_t>(target, 0);
        float d = -1.0f;
        if (vtable == base + kNodeWrapperVtableRvaEarly ||
            (vtable == base + kComponentWrapperVtableRvaEarly && IsNodeInstanceVtable(targetVtable)))
        {
            d = CameraDistance(target);
            if (d >= 0)
            {
                ++g_distNode;
            }
        }
        else if (vtable == base + kComponentWrapperVtableRvaEarly && targetVtable == base + kAdComponentVtableRvaEarly)
        {
            float local[3], world[3];
            for (int k = 0; k < 3; ++k)
            {
                local[k] = Read<int32_t>(target, kComponentLocalTransform + k * 4) / 131072.0f;
                world[k] = Read<int32_t>(target, kComponentWorldTransform + k * 4) / 131072.0f;
                g_componentLocal[k] = local[k];
                g_componentWorld[k] = world[k];
            }
            if (std::fabs(world[0]) < 20000 && std::fabs(world[1]) < 20000 && std::fabs(world[2]) < 5000 &&
                (std::fabs(world[0]) > 1.0f || std::fabs(world[1]) > 1.0f))
            {
                const float dx = world[0] - g_camPos[0], dy = world[1] - g_camPos[1], dz = world[2] - g_camPos[2];
                d = std::sqrt(dx * dx + dy * dy + dz * dz);
                ++g_distComponent;
            }
        }
        if (d >= 0 && (best < 0 || d < best))
        {
            best = d;
        }
    }
    if (best < 0)
    {
        ++g_distUnknown;
        return BoardsGone(aInstance) ? kBoardsGoneDistance : -1.0f;
    }
    return best;
}

// A readable world position for an instance: its first node board, else its first component board. False when none.
bool InstancePosition(const uint8_t* aInstance, float* aOut)
{
    const auto* list = Read<const uint8_t*>(aInstance, kInstanceWrappersEarly);
    const uint32_t count = Read<uint32_t>(aInstance, kInstanceWrapperCountEarly);
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    for (uint32_t i = 0; list && i < count && count <= 64; ++i)
    {
        const void* wrapper = Read<const void*>(list + i * 0x10, 0);
        const auto block = wrapper ? Read<const uint32_t*>(wrapper, kWrapperNodeRef) : nullptr;
        const auto* target = wrapper ? Read<const uint8_t*>(wrapper, kWrapperNode) : nullptr;
        if (!target || !block || *block == 0)
        {
            continue;
        }
        const uintptr_t vtable = Read<uintptr_t>(wrapper, 0), targetVtable = Read<uintptr_t>(target, 0);
        if (vtable == base + kNodeWrapperVtableRvaEarly ||
            (vtable == base + kComponentWrapperVtableRvaEarly && IsNodeInstanceVtable(targetVtable)))
        {
            for (int k = 0; k < 3; ++k)
            {
                aOut[k] = Read<float>(target, kNodePosition + k * 4);
            }
            return true;
        }
        if (vtable == base + kComponentWrapperVtableRvaEarly && targetVtable == base + kAdComponentVtableRvaEarly)
        {
            for (int k = 0; k < 3; ++k)
            {
                aOut[k] = Read<int32_t>(target, kComponentWorldTransform + k * 4) / 131072.0f;
            }
            return true;
        }
    }
    return false;
}

// A change of the picture bound to an instance's meshes. Counted for in-view instances only; three changes within 2 s
// mark the ad as flickering for this summary.
std::atomic<uint64_t> g_totalToFallback{0}, g_totalGoneWithPicture{0}; // this session
uint32_t g_goneWithPicture = 0, g_fallbackLines = 0;                    // since the last summary, under g_seenMutex

// The return addresses above a call, each as module+offset, to name what caused it.
std::string CallerChain()
{
    void* frames[10] = {};
    const USHORT n = RtlCaptureStackBackTrace(2, 10, frames, nullptr);
    std::string out;
    for (USHORT i = 0; i < n; ++i)
    {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                static_cast<LPCWSTR>(frames[i]), &module))
        {
            continue;
        }
        const char* name = module == GetModuleHandleW(nullptr)                       ? "exe"
                           : module == GetModuleHandleW(L"AdSystemOverhaul.dll") ? "aso"
                                                                                     : "other";
        out += Fmt("%s%s+0x%llx", out.empty() ? "" : " < ", name,
                   static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(module)));
    }
    return out;
}

void NotePictureChange(const void* aInstance, uint64_t aBefore, uint64_t aAfter)
{
    if (!g_diagnostics || aBefore == aAfter || Read<uint32_t>(aInstance, kInstanceInViewEarly) == 0)
    {
        return;
    }
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_seenMutex);
    if (aAfter == 0 && BoardsGone(static_cast<const uint8_t*>(aInstance)))
    {
        // Its boards have unloaded, so nothing is left to show the fallback. The game can build the next ad at this
        // address: with the history kept, that ad read as this one coming back a moment later.
        ++g_goneWithPicture;
        ++g_totalGoneWithPicture;
        g_pictures.erase(aInstance);
        g_shownArea.erase(aInstance);
        return;
    }
    ++g_pictureChanges;
    float rect[4] = {Read<float>(aInstance, kRequesterRect), Read<float>(aInstance, kRequesterRect + 4),
                     Read<float>(aInstance, kRequesterRect + 8), Read<float>(aInstance, kRequesterRect + 12)};
    if (aAfter != 0 && g_rectLines < 8)
    {
        ++g_rectLines;
        Log(Fmt("shown rectangle sample: %.4f %.4f %.4f %.4f", rect[0], rect[1], rect[2], rect[3]));
    }
    const float area = std::fabs((rect[2] - rect[0]) * (rect[3] - rect[1]));
    if (g_shownArea.size() > 16384)
    {
        g_shownArea.clear();
    }
    auto shown = g_shownArea.find(aInstance);
    const float shownBefore = shown == g_shownArea.end() ? -1.0f : shown->second;
    if (aBefore != 0 && aAfter == 0)
    {
        ++g_toFallbackInView;
        ++g_totalToFallback;
        if (++g_fallbackLines <= 20)
        {
            float at[3] = {};
            const bool placed = InstancePosition(static_cast<const uint8_t*>(aInstance), at);
            Log(Fmt("in-view ad went to the fallback: %p at %s, %u boards, coverage %.4f%%, %s texture held, ad file 0x%llx, by ",
                    aInstance, placed ? Fmt("(%.1f, %.1f, %.1f)", at[0], at[1], at[2]).c_str() : "no readable position",
                    Read<uint32_t>(aInstance, kInstanceWrapperCountEarly), Read<float>(aInstance, kReqCoverage),
                    Read<const void*>(aInstance, kRequesterTexture) ? "a" : "no",
                    static_cast<unsigned long long>(Read<uint64_t>(aInstance, 0x58))) +
                CallerChain());
        }
    }
    else if (aBefore == 0)
    {
        ++g_changeFromFallback;
    }
    else if (shown == g_shownArea.end() || shown->second <= 0.0f || area <= 0.0f)
    {
        ++g_changeSizeUnknown;
    }
    else if (area > shown->second * 1.5f)
    {
        ++g_changeBigger;
    }
    else if (area < shown->second / 1.5f)
    {
        ++g_changeSmaller;
    }
    else
    {
        ++g_changeSameSize;
    }
    if (aAfter != 0)
    {
        g_shownArea[aInstance] = area;
    }
    if (g_pictures.size() > 8192)
    {
        g_pictures.clear();
    }
    auto& stat = g_pictures[aInstance];
    {
        const char kind = aBefore != 0 && aAfter == 0 ? 'F'
                        : aBefore == 0                ? 'L'
                        : shownBefore <= 0.0f         ? '?'
                        : area > shownBefore * 1.5f   ? '+'
                        : area < shownBefore / 1.5f   ? '-'
                                                      : '=';
        if (stat.changes == 0)
        {
            stat.first = now;
        }
        float pos[3];
        if (InstancePosition(static_cast<const uint8_t*>(aInstance), pos))
        {
            std::copy(pos, pos + 3, stat.pos);
            stat.hasPos = true;
        }
        const void* manager = g_manager.load();
        const uint32_t wanted = manager ? WantedTier(manager, aInstance) : kLowestTier;
        stat.history += Fmt("%llu%c%u/%u ", (now - stat.first) / 100, kind,
                            aAfter != 0 ? (area > 0.99f ? kTopSize : static_cast<uint32_t>(std::sqrt(area) * g_pageW + 0.5f)) : 0u, kTopSize >> wanted);
        if (stat.history.size() > 240)
        {
            stat.history.erase(0, stat.history.find(' ', stat.history.size() - 200) + 1);
        }
    }
    stat.times[stat.next] = now;
    stat.next = (stat.next + 1) % 4;
    ++stat.changes;
    // times[next] is now the change three before this one.
    if (!stat.flickered && stat.changes >= 3 && now - stat.times[(stat.next + 1) % 4] <= 2000)
    {
        stat.flickered = true;
        ++g_flickerAds;
    }
}

using InFrustumFn = bool (*)(void*, const void*);
InFrustumFn g_inFrustumOriginal = nullptr;


using SignInFrustumFn = bool (*)(void*, const void*);
SignInFrustumFn g_signInFrustumOriginal = nullptr;

bool SignInFrustumDetour(void* aWrapper, const void* aFrustum)
{
    const bool in = g_signInFrustumOriginal(aWrapper, aFrustum);
    if (in)
    {
        ++g_signFrustumPass;
        return in;
    }
    const auto* block = Read<const uint32_t*>(aWrapper, 0x18);
    const auto* component = Read<const uint8_t*>(aWrapper, 0x10);
    if (!component || !block || *block == 0)
    {
        ++g_signFrustumNoComponent;
    }
    else
    {
        ++((Read<uint8_t>(component, 0x88) & 2) ? g_signFrustumOutside : g_signFrustumNoBit);
    }
    return in;
}

bool InFrustumDetour(void* aWrapper, const void* aFrustum)
{
    Cost cost(kCostInFrustum);
    bool in = Orig(g_inFrustumOriginal, aWrapper, aFrustum);
    const auto block = Read<const uint32_t*>(aWrapper, kWrapperNodeRef);
    auto* node = Read<uint8_t*>(aWrapper, kWrapperNode);
    if (!in && g_ignoreOcclusion && node && block && *block != 0)
    {
        in = WorldBoxInFrustum(node, aFrustum);
    }
    if (node && block && *block != 0)
    {
        LearnNodeInstanceVtable(Read<uintptr_t>(node, 0));
    }
    if (node && block && *block != 0 && IsWatched(node))
    {
        if (WatchChanged(node, &WatchState::inFrustum, in ? 1 : 0) && g_watchLines.fetch_add(1) < 2000)
        {
            alignas(16) float box[8] = {};
            NodeMeshBox(node, box);
            Log(Fmt("watch: node %p (%.1f, %.1f, %.1f) in frustum %d, coverage %.4f, box (%.1f %.1f %.1f)-(%.1f %.1f "
                    "%.1f)",
                    node, Read<float>(node, kNodePosition), Read<float>(node, kNodePosition + 4),
                    Read<float>(node, kNodePosition + 8), in ? 1 : 0, Read<float>(aWrapper, kWrapperCoverage), box[0],
                    box[1], box[2], box[4], box[5], box[6]));
        }
    }
    return in;
}

bool IsAdLayer(const void* aLayer)
{
    return Read<uintptr_t>(aLayer, 0) == reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + kAdLayerVtableRva;
}

// Fallback-to-live times: when a node ad is given the fallback, and how long until it goes live.
std::mutex g_latencyMutex;
std::unordered_map<const void*, ULONGLONG> g_onFallbackSince;
std::vector<uint32_t> g_latenciesMs; // since the last summary
// Pending ads first found in view (CanSpawnSlot), and their in-view-to-live times since the last summary.
// Pending ads found in view, keyed by wrapper: when this stretch in view began, and when it was last seen in view. A
// stretch ends when the ad goes unseen for kInViewGapMs, so an ad that crossed the screen edge during a pan and came
// back a full turn later is timed from its return.
struct InViewStretch
{
    ULONGLONG since;
    ULONGLONG last;
    // What each spawn check in this stretch met, to say why a slow ad waited.
    uint32_t checks = 0, atCap = 0, poolEmpty = 0, creates = 0, createFails = 0;
    ULONGLONG maxGap = 0;
    ULONGLONG stepAt[4] = {};
    bool acquireFailed = false;
};
std::unordered_map<const void*, const void*> g_instanceWrapper; // under g_latencyMutex: instance -> wrapper it was created for

// Ads that took over kSlowLiveMs from first found in view to live, since the last summary.
constexpr ULONGLONG kSlowLiveMs = 2000;
struct SlowLive
{
    uint32_t ms;
    InViewStretch stretch;
    float position[3];
    bool node;
};
std::vector<SlowLive> g_slowLive;
constexpr ULONGLONG kInViewGapMs = 250;
std::unordered_map<const void*, InViewStretch> g_inViewSince;

void NoteSpawnStep(const void* aInstance, int aStep)
{
    std::lock_guard<std::mutex> lock(g_latencyMutex);
    auto owner = g_instanceWrapper.find(aInstance);
    if (owner == g_instanceWrapper.end())
    {
        return;
    }
    auto stretch = g_inViewSince.find(owner->second);
    if (stretch == g_inViewSince.end())
    {
        return;
    }
    if (aStep < 0)
    {
        stretch->second.acquireFailed = true;
        return;
    }
    if (aStep < 4 && !stretch->second.stepAt[aStep])
    {
        stretch->second.stepAt[aStep] = PlayMs();
    }
}
std::vector<uint32_t> g_inViewMs;
uint32_t g_goneOnFallback = 0;       // left the layer while on the fallback, since the last summary

void NoteSlotFallback(const void* aWrapper)
{
    std::lock_guard<std::mutex> lock(g_slotMutex);
    auto it = g_slotAds.find(aWrapper);
    if (it != g_slotAds.end())
    {
        it->second.fallbackSince = true;
    }
}

void NoteFallback(const void* aWrapper)
{
    NoteSlotFallback(aWrapper);
    std::lock_guard<std::mutex> lock(g_latencyMutex);
    g_onFallbackSince.emplace(aWrapper, PlayMs());
}

void NoteLiveDistance(const void* aWrapper)
{
    const auto block = Read<const uint32_t*>(aWrapper, kWrapperNodeRef);
    const auto* node = Read<const uint8_t*>(aWrapper, kWrapperNode);
    if (!node || !block || *block == 0 || g_cullScale.load() <= 0)
    {
        return;
    }
    const float dx = Read<float>(node, kNodePosition) - g_camPos[0];
    const float dy = Read<float>(node, kNodePosition + 4) - g_camPos[1];
    const float dz = Read<float>(node, kNodePosition + 8) - g_camPos[2];
    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
    int i = 0;
    while (i < kDistanceBuckets - 1 && d >= kDistanceEdges[i])
    {
        ++i;
    }
    ++g_liveDistance[i];
}

void NoteLive(const void* aWrapper)
{
    std::lock_guard<std::mutex> lock(g_latencyMutex);
    if (auto seen = g_inViewSince.find(aWrapper); seen != g_inViewSince.end())
    {
        ++g_trLive;
        const uint32_t ms = static_cast<uint32_t>(PlayMs() - seen->second.since);
        g_inViewMs.push_back(ms);
        if (ms >= kSlowLiveMs && g_slowLive.size() < 256)
        {
            SlowLive slow{ms, seen->second, {}, false};
            const auto block = Read<const uint32_t*>(aWrapper, kWrapperNodeRef);
            if (const auto* node = Read<const uint8_t*>(aWrapper, kWrapperNode); node && block && *block != 0)
            {
                slow.node = true;
                for (int k = 0; k < 3; ++k)
                {
                    slow.position[k] = Read<float>(node, kNodePosition + 4 * k);
                }
            }
            g_slowLive.push_back(slow);
        }
        g_inViewSince.erase(seen);
    }
    auto it = g_onFallbackSince.find(aWrapper);
    if (it != g_onFallbackSince.end())
    {
        NoteLiveDistance(aWrapper);
        g_latenciesMs.push_back(static_cast<uint32_t>(PlayMs() - it->second));
        g_onFallbackSince.erase(it);
    }
}

// An ad that leaves the layer while on the fallback never goes live, and its wrapper's address
// can be reused by a later ad, so it is dropped here.
void NoteGone(const void* aWrapper)
{
    {
        std::lock_guard<std::mutex> lock(g_liveBoardMutex);
        g_liveBoards.erase(aWrapper);
    }
    {
        std::lock_guard<std::mutex> lock(g_districtMutex);
        g_districtDone.erase(aWrapper);
    }
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        g_slotAds.erase(aWrapper);
    }
    std::lock_guard<std::mutex> lock(g_latencyMutex);
    g_inViewSince.erase(aWrapper);
    {
        std::lock_guard<std::mutex> createLock(g_createMutex);
        g_createFailSince.erase(aWrapper);
    }
    g_goneOnFallback += static_cast<uint32_t>(g_onFallbackSince.erase(aWrapper));
}

// The time from a pending ad first found in view to it going live, what a player waits for.
std::string InViewSummary()
{
    std::vector<uint32_t> times;
    std::vector<SlowLive> slow;
    std::vector<std::pair<ULONGLONG, InViewStretch>> waiting;
    const ULONGLONG now = PlayMs();
    {
        std::lock_guard<std::mutex> lock(g_latencyMutex);
        times.swap(g_inViewMs);
        slow.swap(g_slowLive);
        for (const auto& [wrapper, stretch] : g_inViewSince)
        {
            if (now - stretch.last <= kInViewGapMs && now - stretch.since >= kSlowLiveMs)
            {
                waiting.emplace_back(now - stretch.since, stretch);
            }
        }
    }
    std::sort(times.begin(), times.end());
    auto at = [&](double q) { return times.empty() ? 0u : times[static_cast<size_t>(q * (times.size() - 1))]; };
    std::string text = Fmt("\n  in view to live: %zu ads, median %u ms, 90%% %u ms, max %u ms", times.size(), at(0.5),
                           at(0.9), times.empty() ? 0u : times.back());
    // Each spawn check is the game asking CanSpawnComponent for an ad its occlusion test passed; between two checks the
    // ad was not in view by that test (gap), or the frame's spawn budget ran out before it.
    auto describe = [](const InViewStretch& s) {
        std::string steps;
        const char* names[4] = {"created", "texture", "queued", "drawn"};
        for (int k = 0; k < 4; ++k)
        {
            steps += s.stepAt[k] ? Fmt(", %s +%llu ms", names[k], s.stepAt[k] - s.since) : Fmt(", not %s", names[k]);
        }
        return Fmt("checks %u (largest gap %llu ms), at the cap %u, pool empty %u, create %u (failed %u)%s%s", s.checks,
                   s.maxGap, s.atCap, s.poolEmpty, s.creates, s.createFails,
                   s.acquireFailed ? ", a texture refused" : "", steps.c_str());
    };
    std::sort(slow.begin(), slow.end(), [](const SlowLive& a, const SlowLive& b) { return a.ms > b.ms; });
    text += Fmt("\n  in view to live over %llu ms: %zu ads", kSlowLiveMs, slow.size());
    for (size_t i = 0; i < slow.size() && i < 4; ++i)
    {
        const SlowLive& s = slow[i];
        text += s.node ? Fmt("\n    %u ms, node (%.1f, %.1f, %.1f): ", s.ms, s.position[0], s.position[1], s.position[2])
                       : Fmt("\n    %u ms, component: ", s.ms);
        text += describe(s.stretch);
    }
    std::sort(waiting.begin(), waiting.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    text += Fmt("\n  in view and still waiting over %llu ms: %zu ads", kSlowLiveMs, waiting.size());
    for (size_t i = 0; i < waiting.size() && i < 3; ++i)
    {
        text += Fmt("\n    %llu ms: ", waiting[i].first) + describe(waiting[i].second);
    }
    return text;
}

std::string LatencySummary()
{
    std::vector<uint32_t> times;
    size_t waiting = 0, waitingLong = 0;
    uint32_t gone = 0;
    {
        std::lock_guard<std::mutex> lock(g_latencyMutex);
        times.swap(g_latenciesMs);
        gone = g_goneOnFallback;
        g_goneOnFallback = 0;
        const ULONGLONG now = PlayMs();
        for (const auto& [wrapper, since] : g_onFallbackSince)
        {
            ++waiting;
            waitingLong += now - since > 2000 ? 1 : 0;
        }
    }
    std::sort(times.begin(), times.end());
    auto at = [&](double q) { return times.empty() ? 0u : times[static_cast<size_t>(q * (times.size() - 1))]; };
    return Fmt("\n  fallback to live: %zu ads, median %u ms, 90%% %u ms, max %u ms; on the fallback now %zu (%zu "
               "for over 2 s, in view or not); left the layer on the fallback %u",
               times.size(), at(0.5), at(0.9), times.empty() ? 0u : times.back(), waiting, waitingLong, gone) +
           InViewSummary();
}

std::mutex g_drawMutex;
std::unordered_map<const void*, uint32_t> g_redrawsPerInstance; // since the last summary
std::atomic<uint32_t> g_adDrawFrames{0};
std::atomic<uint64_t> g_adQueueSum{0};
std::atomic<uint32_t> g_adQueueMax{0};
std::atomic<uint32_t> g_adPops{0};
std::atomic<uint64_t> g_adBudgetSum{0};
std::atomic<uint32_t> g_adBudgetMax{0};

using LayerDrawFn = void (*)(void*, const void*, void*);
LayerDrawFn g_layerDrawOriginal = nullptr;

void ReturnHeldTextures();
void BindDrawnInstances(void* aLayer);

void SweepStuckBoards(void* aLayer);
void LayerDrawDetour(void* aLayer, const void* aContext, void* aBuilder)
{
    Cost cost(kCostLayerDraw);
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (Read<uintptr_t>(aLayer, 0) == base + kSignLayerVtableRva)
    {
        g_signLayer = aLayer;
        const uint32_t live = Read<uint32_t>(aLayer, kLayerInstanceCount);
        uint32_t seen = g_signMax.load();
        while (live > seen && !g_signMax.compare_exchange_weak(seen, live))
        {
        }
    }
    if (IsAdLayer(aLayer))
    {
        *reinterpret_cast<uint8_t*>(base + kReleaseOutOfViewFlagRva) = 1;
    }
    if (IsAdLayer(aLayer))
    {
        ++g_adLayerFrame;
        if (g_diagnostics)
        {
            static const double qpcPerMs = []
            {
                LARGE_INTEGER f;
                QueryPerformanceFrequency(&f);
                return static_cast<double>(f.QuadPart) / 1000.0;
            }();
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            if (g_frameLastQpc)
            {
                const double ms = static_cast<double>(q.QuadPart - g_frameLastQpc) / qpcPerMs;
                if (ms > kFrameGapMs)
                {
                    ++g_frameGaps;
                    g_frameGapMs += static_cast<uint64_t>(ms);
                }
                else
                {
                    static double played = 1.0; // this thread only
                    played += ms;
                    g_playMs = static_cast<ULONGLONG>(played);
                    ++g_frameBins[(std::min)(static_cast<uint32_t>(ms / kFrameBinMs), kFrameBins - 1)];
                    const auto us = static_cast<uint64_t>(ms * 1000.0);
                    uint64_t top = g_frameMaxUs.load();
                    while (us > top && !g_frameMaxUs.compare_exchange_weak(top, us))
                    {
                    }
                }
            }
            g_frameLastQpc = q.QuadPart;
        }
        ReturnHeldTextures();
        if (void* manager = g_manager.load(); g_diagnostics && manager && g_adLayerFrame.load() % 120 == 0)
        {
            UpdateHolderText(manager);
        }
        if (void* manager = g_manager.load(); g_diagnostics && manager && g_adLayerFrame.load() % kQualityEvery == 0)
        {
            SampleQuality(manager, aLayer);
            PublishLiveStats(manager, aLayer);
        }
        g_costPasses += build::Is251() ? 1 : 0; // the cull pass has no function of its own there: one frame is one pass
        BindDrawnInstances(aLayer);
        if (void* manager = g_manager.load())
        {
            uint32_t heldTier[kTiers] = {}, freeTier[kTiers] = {};
            PoolBySize(manager, heldTier, freeTier);
            for (int t = 0; t < kTiers; ++t)
            {
                g_freePerTier[t] = freeTier[t];
                g_countPerTier[t] = heldTier[t] + freeTier[t];
            }
        }
        ++g_trFrames;
        const ULONGLONG now = GetTickCount64();
        if (now < g_traceUntil.load() && now >= g_traceNext.load())
        {
            g_traceNext = now + 100;
            Log(Fmt("arrival +%4llu ms: frames %u, ad moves refused %u accepted %u, box counter max %u, cull jobs %u, "
                    "swaps %u (reset %u), pending ads in view %u, in view to live %u, live %u",
                    now - g_traceStart.load(), g_trFrames.exchange(0), g_trRefused.exchange(0), g_trAccepted.exchange(0),
                    g_trCounterMax.exchange(0), g_trCull.exchange(0), g_trSwaps.exchange(0), g_trResets.exchange(0),
                    g_trInView.exchange(0), g_trLive.exchange(0), Read<uint32_t>(aLayer, kLayerInstanceCount)));
        }
        auto* spawnBudget = static_cast<uint8_t*>(aLayer) + kLayerSpawnBudget;
        if (*spawnBudget != g_spawnsPerFrame)
        {
            *spawnBudget = static_cast<uint8_t>(g_spawnsPerFrame);
        }
        const uint32_t queued = Read<uint32_t>(aLayer, kLayerDrawQueueCount);
        const uint32_t wanted = (queued + kRedrawClearFrames - 1) / kRedrawClearFrames; // every waiting ad this frame
        const uint32_t most = (std::max)(g_redrawsPerFrame, g_redrawsPerFrameMax);
        const uint32_t redraws = (std::min)((std::max)(wanted, g_redrawsPerFrame), most);
        auto* budget = static_cast<uint8_t*>(aLayer) + kLayerDrawBudget;
        if (*budget != redraws)
        {
            *budget = static_cast<uint8_t>(redraws);
        }
        ++g_adDrawFrames;
        g_adQueueSum += queued;
        g_adBudgetSum += redraws;
        uint32_t top = g_adBudgetMax.load();
        while (redraws > top && !g_adBudgetMax.compare_exchange_weak(top, redraws))
        {
        }
        uint32_t seen = g_adQueueMax.load();
        while (queued > seen && !g_adQueueMax.compare_exchange_weak(seen, queued))
        {
        }
    }
    Orig(g_layerDrawOriginal, aLayer, aContext, aBuilder);
    if (IsAdLayer(aLayer))
    {
        if (g_recoverStuckAds)
        {
            SweepStuckBoards(aLayer);
        }
        MaybeSummary();
    }
}

using PopDrawFn = void* (*)(void*, void*);
PopDrawFn g_popDrawOriginal = nullptr;

// The fourth argument (r9) is the render texture the new instance draws into; the hook passes it through.
using CreateInstanceFn = void* (*)(void*, void*, const void*, void*);
CreateInstanceFn g_createInstanceOriginal = nullptr;

void* CreateInstanceDetour(void* aLayer, void* aOut, const void* aEntry, void* aTarget)
{
    Cost cost(kCostCreateInstance);
    void* result = Orig(g_createInstanceOriginal, aLayer, aOut, aEntry, aTarget);
    const void* wrapper = aEntry ? Read<const void*>(aEntry, 0) : nullptr;
    if (!wrapper)
    {
        return result;
    }
    ++g_createCalls;
    const ULONGLONG now = PlayMs();
    {
        std::lock_guard<std::mutex> latencyLock(g_latencyMutex);
        if (auto stretch = g_inViewSince.find(wrapper); stretch != g_inViewSince.end())
        {
            ++stretch->second.creates;
            stretch->second.createFails += Read<const void*>(aOut, 0) ? 0 : 1;
            if (const void* instance = Read<const void*>(aOut, 0))
            {
                if (g_instanceWrapper.size() > 8192)
                {
                    g_instanceWrapper.clear();
                }
                g_instanceWrapper[instance] = wrapper;
                if (!stretch->second.stepAt[0])
                {
                    stretch->second.stepAt[0] = now;
                }
            }
        }
    }
    std::lock_guard<std::mutex> lock(g_createMutex);
    if (!Read<const void*>(aOut, 0))
    {
        ++g_createFails;
        g_createFailSince.try_emplace(wrapper, now);
    }
    else if (auto it = g_createFailSince.find(wrapper); it != g_createFailSince.end())
    {
        g_createWaitMs.push_back(static_cast<uint32_t>(now - it->second));
        g_createFailSince.erase(it);
    }
    return result;
}


using ReplaceTextureFn = void (*)(void*, const void*);
ReplaceTextureFn g_replaceTextureOriginal = nullptr;

// After the swap, takes the old texture back out of the free list until the instance's new picture is bound.
void ReplaceTextureDetour(void* aManager, const void* aRequester)
{
    Cost cost(kCostReplaceTexture);
    const void* requester = aRequester ? Read<const void*>(aRequester, 0) : nullptr;
    int32_t before = -1;
    if (g_drawBeforeShow && requester)
    {
        LockManager(aManager);
        before = HeldIndex(aManager, requester);
        UnlockManager(aManager);
    }
    Orig(g_replaceTextureOriginal, aManager, aRequester);
    WatchStep(requester, "texture swap applied (ReplaceTexture)");
    if (before < 0)
    {
        return;
    }
    bool taken = false;
    LockManager(aManager);
    if (HeldIndex(aManager, requester) != before)
    {
        auto* freeList = Read<uint32_t*>(aManager, kMgrFree);
        auto* freeCount = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(aManager) + kMgrFreeCount);
        for (uint32_t i = 0; freeList && i < *freeCount; ++i)
        {
            if (freeList[i] == static_cast<uint32_t>(before))
            {
                freeList[i] = freeList[*freeCount - 1];
                --*freeCount;
                taken = true;
                break;
            }
        }
    }
    UnlockManager(aManager);
    if (taken)
    {
        std::lock_guard<std::mutex> lock(g_bindMutex);
        g_heldTextures.push_back({aManager, static_cast<uint32_t>(before), g_adLayerFrame.load()});
        ++g_texturesHeldBack;
    }
}

// Each ad-layer frame: textures held back for kHoldFrames frames go back to the free list.
void ReturnHeldTextures()
{
    std::vector<HeldTexture> due;
    {
        std::lock_guard<std::mutex> lock(g_bindMutex);
        const uint32_t now = g_adLayerFrame.load();
        for (size_t i = 0; i < g_heldTextures.size();)
        {
            if (now - g_heldTextures[i].frame >= kHoldFrames)
            {
                due.push_back(g_heldTextures[i]);
                g_heldTextures[i] = g_heldTextures.back();
                g_heldTextures.pop_back();
            }
            else
            {
                ++i;
            }
        }
    }
    if (g_diagnostics && !due.empty())
    {
        // A held-back texture going back to the pool while some board's meshes were last bound to it: the hold ended
        // before that board was bound to something else.
        std::unordered_set<uint64_t> boundKeys;
        {
            std::lock_guard<std::mutex> lock(g_bindMutex);
            for (const auto& [instance, key] : g_boundTexture)
            {
                boundKeys.insert(key);
            }
        }
        for (const auto& held : due)
        {
            const auto* entries = Read<const uint8_t*>(held.manager, kMgrTextures);
            if (entries && boundKeys.count(EntryKey(entries + held.index * kTexStride)))
            {
                ++g_returnedWhileShown;
            }
        }
    }
    for (const auto& held : due)
    {
        LockManager(held.manager);
        auto* freeList = Read<uint32_t*>(held.manager, kMgrFree);
        auto* freeCount = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(held.manager) + kMgrFreeCount);
        const uint32_t capacity = Read<uint32_t>(held.manager, kMgrFree + 8);
        if (freeList && *freeCount < capacity)
        {
            freeList[(*freeCount)++] = held.index;
            ++g_texturesReturned;
        }
        UnlockManager(held.manager);
    }
}

RefreshFn g_refreshAdOriginal = nullptr;
RefreshFn g_refreshSignOriginal = nullptr;

// Holds a binding to a texture the meshes have not shown yet until the instance is popped for its draw.
void RefreshWith(void* aInstance, RefreshFn aOriginal)
{
    const void* texture = Read<const void*>(aInstance, kRequesterTexture);
    {
        std::lock_guard<std::mutex> lock(g_bindMutex);
        auto it = g_boundTexture.find(aInstance);
        const uint64_t shown = texture ? ShownKey(aInstance) : 0;
        const uint64_t before = it == g_boundTexture.end() ? 0 : it->second;
        const bool changed = it == g_boundTexture.end() || it->second != shown;
        if (g_drawBeforeShow && changed && texture)
        {
            g_pendingBind[aInstance] = aOriginal;
            ++g_bindsHeld;
            WatchStep(aInstance, before == 0 ? "bind held, a new texture (nothing bound before)" : "bind held, a new texture");
            return;
        }
        if (g_boundTexture.size() > 16384)
        {
            g_boundTexture.clear();
        }
        g_boundTexture[aInstance] = shown;
        NotePictureChange(aInstance, before, shown);
        ++g_bindsAtOnce;
    }
    Orig(aOriginal, aInstance);
}

// The game's RefreshComponentsRenderTarget. Every bind of an ad goes through here.
void BindAd(void* aInstance)
{
    g_refreshAdOriginal(aInstance);
    // 2.51 has no function that sets an ad's own picture on one board, so its boards are noted as live here.
    if (g_diagnostics && build::Is251() && Read<const void*>(aInstance, kRequesterTexture))
    {
        const auto* list = Read<const uint8_t*>(aInstance, kInstanceWrappersEarly);
        for (uint32_t i = 0, count = list ? Read<uint32_t>(aInstance, kInstanceWrapperCountEarly) : 0; i < count; ++i)
        {
            NoteLive(Read<const void*>(list + i * 0x10, 0));
        }
    }
}

void RefreshAdDetour(void* aInstance)
{
    Cost cost(kCostRefreshAd);
    RefreshWith(aInstance, &BindAd);
}

void RefreshSignDetour(void* aInstance)
{
    Cost cost(kCostRefreshSign);
    RefreshWith(aInstance, g_refreshSignOriginal);
}

// Instances popped for their draw this ad-layer frame whose binding is held; bound at the start of the next frame, when
// the draw recorded in this one has run.
std::vector<std::pair<void*, uint32_t>> g_drawnAwaitingBind; // under g_bindMutex: instance, frame popped

// Every instance popped for its draw is noted, whether or not it holds a bind yet: the game swaps a pending texture in
// (ApplyReplacementTexture, from Draw) after the pop, and that swap's bind is held only then.
void ApplyHeldBind(void* aInstance)
{
    NoteSpawnStep(aInstance, 3);
    std::lock_guard<std::mutex> lock(g_bindMutex);
    if (g_drawnAwaitingBind.size() < 65536)
    {
        g_drawnAwaitingBind.emplace_back(aInstance, g_adLayerFrame.load());
    }
}

// Binds the instances drawn in an earlier frame that are still live on aLayer.
void BindDrawnInstances(void* aLayer)
{
    Cost cost(kCostBindDrawn);
    std::vector<std::pair<void*, RefreshFn>> ready;
    {
        std::lock_guard<std::mutex> lock(g_bindMutex);
        const uint32_t now = g_adLayerFrame.load();
        // A pending bind is cleared at its instance's draw; an instance destroyed before that (its slot taken, its
        // sector unloaded) would leave it for good, and a later instance at the same address would inherit it. So every
        // kPruneFrames frames the binds and bound pictures of instances no longer live are dropped.
        const bool prune = now % kPruneFrames == 0 && (!g_pendingBind.empty() || !g_boundTexture.empty());
        if (g_drawnAwaitingBind.empty() && !prune)
        {
            return;
        }
        void* layers[2] = {aLayer, g_signLayer.load()};
        std::unordered_set<const void*> liveSet;
        for (void* layer : layers)
        {
            const auto* live = layer ? Read<const uint8_t*>(layer, kLayerInstancesEarly) : nullptr;
            const uint32_t liveCount = layer ? Read<uint32_t>(layer, kLayerInstanceCount) : 0;
            for (uint32_t k = 0; live && k < liveCount; ++k)
            {
                liveSet.insert(Read<void*>(live + k * 0x10, 0));
            }
        }
        if (prune)
        {
            for (auto it = g_pendingBind.begin(); it != g_pendingBind.end();)
            {
                if (liveSet.count(it->first))
                {
                    ++it;
                    continue;
                }
                it = g_pendingBind.erase(it);
                ++g_pendingBindsPruned;
            }
            for (auto it = g_boundTexture.begin(); it != g_boundTexture.end();)
            {
                it = liveSet.count(it->first) ? std::next(it) : g_boundTexture.erase(it);
            }
        }
        for (size_t i = 0; i < g_drawnAwaitingBind.size();)
        {
            auto [instance, frame] = g_drawnAwaitingBind[i];
            if (frame == now)
            {
                ++i;
                continue;
            }
            const bool alive = liveSet.count(instance) != 0;
            auto it = g_pendingBind.find(instance);
            if (alive && it != g_pendingBind.end())
            {
                ready.emplace_back(instance, it->second);
                g_pendingBind.erase(it);
                const uint64_t shownNow = Read<const void*>(instance, kRequesterTexture) ? ShownKey(instance) : 0;
                auto prev = g_boundTexture.find(instance);
                NotePictureChange(instance, prev == g_boundTexture.end() ? 0 : prev->second, shownNow);
                g_boundTexture[instance] = shownNow;
                ++g_bindsApplied;
                WatchStep(instance, "bind released after its draw");
            }
            else if (!alive)
            {
                g_pendingBind.erase(instance);
            }
            g_drawnAwaitingBind[i] = g_drawnAwaitingBind.back();
            g_drawnAwaitingBind.pop_back();
        }
    }
    for (auto& [instance, refresh] : ready)
    {
        Orig(refresh, instance);
    }
}

using ReleaseTextureFn = void (*)(void*, const void*);
ReleaseTextureFn g_releaseTextureOriginal = nullptr;

// The per-instance update hands an out-of-view instance's texture back every frame. An ad or a street sign keeps it,
// to give up only to an ad or sign in view (ServeTextureDemand). Given back here, an out-of-view sign kept showing the
// texture, since it binds nothing out of view, and an ad drawn into it showed on the sign.
void ReleaseTextureDetour(void* aManager, const void* aRequester)
{
    Cost cost(kCostReleaseTexture);
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == base + kOutOfViewReleaseReturnRva)
    {
        const void* requester = aRequester ? Read<const void*>(aRequester, 0) : nullptr;
        if (requester && IsAdInstanceVtable(Read<uintptr_t>(requester, 0)))
        {
            ++g_texturesKept;
            return;
        }
        if (IsSignInstance(requester))
        {
            ++g_signTexturesKept;
            return;
        }
        ++g_texturesReleasedOutOfView;
    }
    else
    {
        ++g_texturesReleasedOther;
    }
    if (g_diagnostics && aRequester && Read<const void*>(aRequester, kRequesterTexture))
    {
        // The texture goes back to the pool: count it when the requester's meshes were last bound to it, so they show
        // whatever is drawn there next until the game binds them to something else.
        const uint64_t key = ShownKey(aRequester);
        std::lock_guard<std::mutex> lock(g_bindMutex);
        const auto it = g_boundTexture.find(aRequester);
        if (it != g_boundTexture.end() && it->second == key)
        {
            ++(Read<uint32_t>(aRequester, kInstanceInViewEarly) != 0 ? g_releasedWhileShownInView
                                                                      : g_releasedWhileShownOutOfView);
        }
    }
    Orig(g_releaseTextureOriginal, aManager, aRequester);
}

using AddRedrawFn = void (*)(void*, const void*);
AddRedrawFn g_addRedrawOriginal = nullptr;

void AddRedrawDetour(void* aLayer, const void* aHandle)
{
    Cost cost(kCostAddRedraw);
    const void* watched = Read<const void*>(aHandle, 0);
    if (g_diagnostics && watched)
    {
        ++g_addCalls;
        if (Read<uint32_t>(watched, 0x94) != 0)
        {
            ++g_addWhileQueued;
        }
    }
    if (g_watchRadius <= 0 || !watched || !IsWatchedInstance(static_cast<const uint8_t*>(watched)))
    {
        watched = nullptr;
    }
    const uint32_t queuedBefore = watched ? Read<uint32_t>(aLayer, kLayerDrawQueueCount) : 0;
    // The game queues an instance only when its widget tree has loaded (Widget::AreResourcesLoaded, vfunc +0x150, on each
    // child at [instance+0x80]+0x1d0). The node +0x190 logged below is IsCensored (== 2), shown for the watch only.
    std::string nodeStates;
    if (watched)
    {
        const auto* list = Read<const uint8_t*>(watched, kInstanceWrappersEarly);
        const uint32_t count = Read<uint32_t>(watched, kInstanceWrapperCountEarly);
        const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        for (uint32_t i = 0; list && i < count && i < 8; ++i)
        {
            const auto* wrapper = Read<const uint8_t*>(list + i * 0x10, 0);
            const auto block = wrapper ? Read<const uint32_t*>(wrapper, kWrapperNodeRef) : nullptr;
            const auto* node = wrapper ? Read<const uint8_t*>(wrapper, kWrapperNode) : nullptr;
            if (wrapper && Read<uintptr_t>(wrapper, 0) == base + kNodeWrapperVtableRvaEarly && node && block && *block)
            {
                nodeStates += Fmt(" %u", Read<uint32_t>(node, 0x190));
            }
            else
            {
                nodeStates += " -";
            }
        }
    }
    const uint32_t flagsBefore[4] = {watched ? Read<uint32_t>(watched, 0x94) : 0, watched ? Read<uint32_t>(watched, 0x98) : 0,
                                     watched ? Read<uint32_t>(watched, 0x9C) : 0, watched ? Read<uint8_t>(watched, 0xA4) : 0u};
    if (IsAdLayer(aLayer))
    {
        if (const void* instance = Read<const void*>(aHandle, 0))
        {
            NoteSpawnStep(instance, 2);
            LearnAdInstanceVtable(Read<uintptr_t>(instance, 0));
        }
    }
    if (g_redrawNewFirst)
    {
        const void* instance = Read<const void*>(aHandle, 0);
        if (instance && Read<uint32_t>(instance, kInstanceCameIntoView) != 0)
        {
            std::lock_guard<std::mutex> lock(g_firstMutex);
            if (g_redrawFirst.size() > 4096)
            {
                g_redrawFirst.clear();
            }
            g_redrawFirst.insert(instance);
        }
    }
    t_redrawInstance = IsAdLayer(aLayer) ? Read<const void*>(aHandle, 0) : nullptr;
    // An ad in view and not yet queued that comes out of the call still unqueued was refused.
    const auto* asked = static_cast<const uint8_t*>(t_redrawInstance);
    const bool candidate = g_diagnostics && asked && Read<uint32_t>(asked, kInstanceInViewEarly) != 0 &&
                           Read<uint32_t>(asked, 0x94) == 0;
    Orig(g_addRedrawOriginal, aLayer, aHandle);
    t_redrawInstance = nullptr;
    if (candidate)
    {
        NoteRedrawAnswer(asked);
    }
    if (watched && WatchRepeatDue(watched, 0x5245445241570000ull) && g_watchLines.fetch_add(1) < 2000)
    {
        Log(Fmt("watch: instance %p asked into the redraw queue: +0x94 %u, +0x98 %u, +0x9C %u, +0xA4 %u; layer +0x15C %u, "
                "queue %u -> %u, +0xA4 after %u; node +0x190:%s",
                watched, flagsBefore[0], flagsBefore[1], flagsBefore[2], flagsBefore[3], Read<uint32_t>(aLayer, 0x15C),
                queuedBefore, Read<uint32_t>(aLayer, kLayerDrawQueueCount), static_cast<uint32_t>(Read<uint8_t>(watched, 0xA4)),
                nodeStates.c_str()));
    }
}

// Swaps the oldest queued instance that came into view to the head of the ring, under the queue's own lock.
void MoveNewToHead(void* aLayer)
{
    {
        std::lock_guard<std::mutex> lock(g_firstMutex);
        if (g_redrawFirst.empty())
        {
            return;
        }
    }
    auto* spin = reinterpret_cast<volatile char*>(static_cast<uint8_t*>(aLayer) + kLayerQueueLock);
    while (_InterlockedCompareExchange8(spin, static_cast<char>(0xFF), 0) != 0)
    {
        YieldProcessor();
    }
    auto* data = Read<uint8_t*>(aLayer, kLayerQueueData);
    const uint32_t capacity = Read<uint32_t>(aLayer, kLayerQueueCapacity);
    const uint32_t count = Read<uint32_t>(aLayer, kLayerDrawQueueCount);
    const uint32_t head = Read<uint32_t>(aLayer, kLayerQueueHead);
    if (data && capacity && count > 1 && head < capacity)
    {
        std::lock_guard<std::mutex> lock(g_firstMutex);
        bool found = false;
        for (uint32_t i = 0; i < count && i < capacity; ++i)
        {
            const uint32_t at = (head + i) % capacity;
            const void* instance = Read<const void*>(data + at * kQueueEntry, 0);
            if (instance && g_redrawFirst.count(instance))
            {
                if (i > 0)
                {
                    uint8_t swap[kQueueEntry];
                    std::memcpy(swap, data + at * kQueueEntry, kQueueEntry);
                    std::memmove(data + at * kQueueEntry, data + head * kQueueEntry, kQueueEntry);
                    std::memcpy(data + head * kQueueEntry, swap, kQueueEntry);
                    ++g_movedFirst;
                }
                found = true;
                break;
            }
        }
        if (!found)
        {
            g_redrawFirst.clear();
        }
    }
    _InterlockedExchange8(spin, 0);
}

// The first redraw of a watched slot's instance after its ad was set.
void NoteWatchedDraw(const void* aInstance)
{
    std::lock_guard<std::mutex> lock(g_watchAdMutex);
    if (g_watchAdSetAt.empty())
    {
        return;
    }
    const auto* list = Read<const uint8_t*>(aInstance, kInstanceWrappersEarly);
    const uint32_t count = Read<uint32_t>(aInstance, kInstanceWrapperCountEarly);
    for (uint32_t i = 0; list && i < count && i < 64; ++i)
    {
        const void* wrapper = Read<const void*>(list + i * 0x10, 0);
        auto it = g_watchAdSetAt.find(wrapper);
        if (it == g_watchAdSetAt.end())
        {
            continue;
        }
        if (g_watchLines.fetch_add(1) < 2000)
        {
            Log(Fmt("watch: slot %p first redrawn %llu ms after its ad was set", wrapper,
                    static_cast<unsigned long long>(PlayMs() - it->second)));
        }
        g_watchAdSetAt.erase(it);
    }
}

void* PopDrawDetour(void* aLayer, void* aOut)
{
    Cost cost(kCostPopDraw);
    if (g_redrawNewFirst)
    {
        MoveNewToHead(aLayer);
    }
    void* result = Orig(g_popDrawOriginal, aLayer, aOut);
    const void* instance = Read<const void*>(aOut, 0);
    if (instance && g_redrawNewFirst)
    {
        std::lock_guard<std::mutex> lock(g_firstMutex);
        g_redrawFirst.erase(instance);
    }
    if (instance && g_watchRadius > 0)
    {
        NoteWatchedDraw(instance);
        WatchStep(instance, "popped for its draw");
    }
    if (instance)
    {
        ApplyHeldBind(const_cast<void*>(instance));
    }
    if (instance && IsAdLayer(aLayer))
    {
        ++g_adPops;
        std::lock_guard<std::mutex> lock(g_drawMutex);
        ++g_redrawsPerInstance[instance];
        const uint32_t frame = g_adLayerFrame.load();
        auto [last, fresh] = g_lastRedrawFrame.try_emplace(instance, frame);
        if (!fresh)
        {
            const uint32_t gap = frame - last->second;
            if (gap >= 1)
            {
                ++g_redrawGap[gap < 4 ? gap - 1 : 3];
            }
            last->second = frame;
        }
        if (g_lastRedrawFrame.size() > 8192)
        {
            g_lastRedrawFrame.clear();
        }
    }
    return result;
}

std::string RedrawSummary(double aSeconds)
{
    std::vector<uint32_t> counts;
    {
        std::lock_guard<std::mutex> lock(g_drawMutex);
        for (const auto& [instance, n] : g_redrawsPerInstance)
        {
            counts.push_back(n);
        }
        g_redrawsPerInstance.clear();
    }
    const uint32_t frames = g_adDrawFrames.exchange(0);
    const uint64_t queueSum = g_adQueueSum.exchange(0);
    const uint32_t queueMax = g_adQueueMax.exchange(0);
    const uint32_t pops = g_adPops.exchange(0);
    if (!frames)
    {
        return {};
    }
    std::sort(counts.begin(), counts.end());
    auto rate = [&](size_t i) { return counts.empty() ? 0.0 : counts[i] / aSeconds; };
    const uint64_t budgetSum = g_adBudgetSum.exchange(0);
    const uint32_t budgetMax = g_adBudgetMax.exchange(0);
    return Fmt("\n  ad redraws: %u frames, budget avg %.1f max %u a frame, waiting avg %.1f max %u, %.2f redraws a frame; %zu "
               "instances redrawn, each per second min %.1f median %.1f max %.1f; animated (5 a second or more) %zu; moved to the front %u",
               frames, static_cast<double>(budgetSum) / frames, budgetMax, static_cast<double>(queueSum) / frames, queueMax,
               static_cast<double>(pops) / frames, counts.size(), rate(0), rate(counts.size() / 2),
               rate(counts.empty() ? 0 : counts.size() - 1),
               static_cast<size_t>(std::count_if(counts.begin(), counts.end(),
                                                 [&](uint32_t n) { return n / aSeconds >= 5.0; })),
               g_movedFirst.exchange(0));
}

using SignFallbackFn = void (*)(void*, void*);
SignFallbackFn g_signFallbackOriginal = nullptr;

void SignFallbackDetour(void* aLayer, void* aComponent)
{
    Cost cost(kCostSignFallback);
    ++g_signFallbacks;
    g_signLayer = aLayer;
    Orig(g_signFallbackOriginal, aLayer, aComponent);
}

using ReleaseFn = void (*)(void*);
ReleaseFn g_releaseOriginal = nullptr;

// WorldFluffLayer live instances: an array of 16-byte entries at +0x150 (count +0x15C), the instance
// first. An instance holds its wrappers at +0x180 (16-byte entries, count +0x18C), is in view while
// +0x98 is non-zero, and counts ticks out of view at +0xA0; ReleaseOutOfFrustumInstances releases it
// once that count passes 120 (0x78).
constexpr size_t kLayerInstances = 0x150;
constexpr size_t kInstanceInView = 0x98;
constexpr size_t kInstanceOutTicks = 0xA0;
constexpr size_t kInstanceWrappers = 0x180;
constexpr size_t kInstanceAdFile = 0x58;   // the ad's widget file, and
constexpr size_t kInstanceAdLayout = 0x60; // the layout in it: what FindCompatibleInstance compares
constexpr size_t kInstanceWrapperCount = 0x18C;

constexpr uint32_t kReleaseAfterTicks = 0x78;

// AdvertisementsLayer vtable +0x1F0, CanSpawnComponent (0x1407b2ad0, mov al, 1; ret): ProcessPendingComponents
// asks it for every pending ad that is in view, just before the live cap check. Too short to detour, so the ad
// layer's vtable slot is pointed here instead; it answers as the game does and notes an in-view ad found at the cap.
constexpr size_t kCanSpawnSlot = 0x1F0;
const build::Address kCanSpawnRva{0x7b2ad0, 0x2a19a0};
bool CanSpawnSlot(void* aLayer, const void* aEntry)
{
    Cost cost(kCostCanSpawn);
    if (aEntry)
    {
        const void* wrapper = Read<const void*>(aEntry, 0);
        const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        const uintptr_t vtable = wrapper ? Read<uintptr_t>(wrapper, 0) : 0;
        if (vtable == base + kNodeWrapperVtableRvaEarly)
        {
            ++g_pendingNodeWrappers;
        }
        else if (vtable == base + kComponentWrapperVtableRvaEarly)
        {
            ++g_pendingComponentWrappers;
        }
        else
        {
            ++g_pendingOtherWrappers;
        }
    }
    ++g_inViewCalls;
    ++g_trInView;
    if (aEntry && g_diagnostics)
    {
        std::lock_guard<std::mutex> lock(g_latencyMutex);
        const ULONGLONG now = PlayMs();
        auto [it, fresh] = g_inViewSince.try_emplace(Read<const void*>(aEntry, 0), InViewStretch{now, now});
        if (!fresh)
        {
            if (now - it->second.last > kInViewGapMs)
            {
                it->second = InViewStretch{now, now};
            }
            else
            {
                it->second.maxGap = (std::max)(it->second.maxGap, now - it->second.last);
            }
            it->second.last = now;
        }
        ++it->second.checks;
        if (Read<uint32_t>(aLayer, kLayerInstanceCount) >= AdCap(aLayer))
        {
            ++it->second.atCap;
        }
        else if (const void* manager = g_manager.load(); manager && Read<uint32_t>(manager, kMgrFreeCount) == 0)
        {
            ++it->second.poolEmpty;
        }
    }
    // The game checks the live cap next, then spawns nothing while the texture pool has no free texture.
    if (aEntry && Read<uint32_t>(aLayer, kLayerInstanceCount) >= AdCap(aLayer))
    {
        ++g_inViewAtCap;
        std::lock_guard<std::mutex> lock(g_wantMutex);
        g_wantSlot.insert(Read<const void*>(aEntry, 0));
    }
    else if (const void* manager = g_manager.load(); aEntry && manager && Read<uint32_t>(manager, kMgrFreeCount) == 0)
    {
        ++g_spawnPoolEmpty;
        const void* wrapper = Read<const void*>(aEntry, 0);
        const float coverage = wrapper ? Read<float>(wrapper, kWrapperCoverage) * 100.0f : 0.0f;
        NoteDemand(wrapper, TierForCoverage(manager, coverage), kLowestTier, 2, false);
    }
    return true;
}

// StreetSignsLayer vtable +0x1F0, StreetSignsLayer::CanSpawnComponent (0x140811118): asked by ProcessPendingComponents
// for every pending sign that passed the visibility test. The game refuses a sign whose wrapper HasLCDScreen (vfunc +0x100)
// while the layer's count at +0x304 is 20 or more, and a refused message screen stays on its fallback picture. This allows
// every sign: the texture pool, checked next, is the limit.
const build::Address kSignCanSpawnRva{0x811118, 0xbebe90};
bool SignCanSpawnSlot(void*, const void*)
{
    ++g_signSpawnAsks;
    return true;
}

// StreetSignWidgetComponentWrapper vtable (0x1430635d0) +0x90 (0x140605ea0) stores the frustum test at +0x5C.
// WorldFluffLayer::ProcessPendingComponents calls it for each pending sign and returns to 0x140605c7f; any other
// return address is a sign the pending loop is not looking at. Counted here by caller and answer.
const build::Address kSignWrapperVtableRva{0x30635d0, 0x46d3b18};
constexpr uintptr_t kSignFrustumUpdateSlot = 0x90;
const build::Address kSignFrustumUpdateRva{0x605ea0, 0x1a3bff0};
const build::Address kPendingLoopReturnRva{0x605c7f, 0x0};
using SignFrustumUpdateFn = void (*)(void*, const void*);
SignFrustumUpdateFn g_signFrustumUpdateOriginal = nullptr;
void SignFrustumUpdateSlot(void* aWrapper, const void* aFrustum)
{
    const auto caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    g_signFrustumUpdateOriginal(aWrapper, aFrustum);
    const bool in = Read<uint8_t>(aWrapper, 0x5c) != 0;
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (caller == base + kPendingLoopReturnRva)
    {
        ++(in ? g_signPendingIn : g_signPendingOut);
    }
    else
    {
        ++(in ? g_signOtherIn : g_signOtherOut);
        g_signOtherCaller = caller - base;
    }
}

void PatchSignFrustumUpdateSlot()
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* slot = reinterpret_cast<uintptr_t*>(base + kSignWrapperVtableRva + kSignFrustumUpdateSlot);
    if (*slot != base + kSignFrustumUpdateRva)
    {
        Log("street sign wrapper frustum update slot: unexpected target - not game 2.5, not patched");
        return;
    }
    DWORD old = 0;
    if (VirtualProtect(slot, sizeof(uintptr_t), PAGE_READWRITE, &old))
    {
        g_signFrustumUpdateOriginal = reinterpret_cast<SignFrustumUpdateFn>(*slot);
        *slot = reinterpret_cast<uintptr_t>(&SignFrustumUpdateSlot);
        VirtualProtect(slot, sizeof(uintptr_t), old, &old);
        Log("street sign wrapper frustum update slot: patched");
    }
}

void PatchSignCanSpawnSlot()
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* slot = reinterpret_cast<uintptr_t*>(base + kSignLayerVtableRva + kCanSpawnSlot);
    if (*slot != base + kSignCanSpawnRva)
    {
        Log("street sign layer CanSpawnComponent slot: unexpected target - not game 2.5, not patched");
        return;
    }
    DWORD old = 0;
    if (VirtualProtect(slot, sizeof(uintptr_t), PAGE_READWRITE, &old))
    {
        *slot = reinterpret_cast<uintptr_t>(&SignCanSpawnSlot);
        VirtualProtect(slot, sizeof(uintptr_t), old, &old);
        Log("street sign layer CanSpawnComponent slot: patched, no limit on live message screens (game default 20)");
    }
}

void PatchCanSpawnSlot()
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* slot = reinterpret_cast<uintptr_t*>(base + kAdLayerVtableRva + kCanSpawnSlot);
    if (*slot != base + kCanSpawnRva)
    {
        Log("ad layer CanSpawnComponent slot: unexpected target - not game 2.5, not patched");
        return;
    }
    DWORD old = 0;
    if (VirtualProtect(slot, sizeof(uintptr_t), PAGE_READWRITE, &old))
    {
        *slot = reinterpret_cast<uintptr_t>(&CanSpawnSlot);
        VirtualProtect(slot, sizeof(uintptr_t), old, &old);
        Log("ad layer CanSpawnComponent slot: patched");
    }
}

// WorldFluffLayer vtable +0x208, FindCompatibleInstanceForRemoval (2.5 0x140d90718, 2.51 0x140ac2560). WorldFluffLayer::Tick
// calls it for each board that left the layer, takes the board off the instance it returns and removes instances left with no
// board. The game's answer is the first live instance with the board's ad file and layout. A random ad is picked only as its
// instance is made, so boards on the same ad have an instance each, and the first match is often another board's: the board is not
// on its list, nothing is removed, and its own instance stays live with no board for the rest of the session. This answers
// with the instance that lists the board. The handle returned holds a strong reference, which the caller drops.
constexpr size_t kFindForRemovalSlot = 0x208;
const build::Address kFindForRemovalRva{0xd90718, 0xac2560};
std::atomic<uint32_t> g_removalAsked{0}, g_removalFound{0}, g_removalGameWrong{0}; // since the last summary
std::atomic<uint64_t> g_totalRemovalGameWrong{0};
void** FindForRemovalSlot(void* aLayer, void** aOut, void* const* aBoard)
{
    aOut[0] = aOut[1] = nullptr;
    ++g_removalAsked;
    const auto* entries = Read<const uint8_t*>(aLayer, kLayerInstances);
    const uint32_t live = Read<uint32_t>(aLayer, kLayerInstanceCount);
    const void* board = aBoard ? *aBoard : nullptr;
    for (uint32_t i = 0; entries && board && i < live; ++i)
    {
        auto* instance = Read<uint8_t*>(entries, i * 16);
        const auto* list = instance ? Read<const uint8_t*>(instance, kInstanceWrappers) : nullptr;
        const uint32_t count = list ? Read<uint32_t>(instance, kInstanceWrapperCount) : 0;
        for (uint32_t k = 0; k < count; ++k)
        {
            if (Read<const void*>(list, k * 16) != board)
            {
                continue;
            }
            ++g_removalFound;
            for (uint32_t j = 0; g_diagnostics && j < i; ++j)
            {
                const auto* other = Read<const uint8_t*>(entries, j * 16);
                if (other && Read<uint64_t>(other, kInstanceAdFile) == Read<uint64_t>(instance, kInstanceAdFile) &&
                    Read<uint64_t>(other, kInstanceAdLayout) == Read<uint64_t>(instance, kInstanceAdLayout))
                {
                    ++g_removalGameWrong;
                    ++g_totalRemovalGameWrong;
                    break;
                }
            }
            auto* block = Read<long*>(entries, i * 16 + 8);
            if (block)
            {
                _InterlockedIncrement(block);
            }
            aOut[0] = instance;
            aOut[1] = block;
            return aOut;
        }
    }
    return aOut;
}

void PatchFindForRemovalSlot()
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* slot = reinterpret_cast<uintptr_t*>(base + kAdLayerVtableRva + kFindForRemovalSlot);
    if (*slot != base + kFindForRemovalRva)
    {
        Log("ad layer FindCompatibleInstanceForRemoval slot: unexpected target, not patched: ads of unloaded boards stay live");
        return;
    }
    DWORD old = 0;
    if (VirtualProtect(slot, sizeof(uintptr_t), PAGE_READWRITE, &old))
    {
        *slot = reinterpret_cast<uintptr_t>(&FindForRemovalSlot);
        VirtualProtect(slot, sizeof(uintptr_t), old, &old);
        Log("ad layer FindCompatibleInstanceForRemoval slot: patched");
    }
}

// Vtable slot 3 of both layers is their scalar deleting destructor (??_GAdvertisementsLayer@ink, 0x140f61434;
// ??_GStreetSignsLayer@ink, 0x140f613ac). A save load destroys the layers, and every cached layer pointer must be
// cleared before the memory is freed: the release pass and the summaries read through them.
using LayerDtorFn = void* (*)(void*, uint32_t);
constexpr size_t kLayerDtorSlot = 0x18;
const build::Address kAdLayerDtorRva{0xf61434, 0xd1d120};
const build::Address kSignLayerDtorRva{0xf613ac, 0xbea890};
void ForgetTrackedBoards();
LayerDtorFn g_adLayerDtorOriginal = nullptr;
LayerDtorFn g_signLayerDtorOriginal = nullptr;

void* AdLayerDtorSlot(void* aLayer, uint32_t aFlags)
{
    Cost cost(kCostAdLayerDtor);
    void* expected = aLayer;
    const bool cached = g_adLayer.compare_exchange_strong(expected, nullptr);
    Log(Fmt("ad layer destroyed%s", cached ? ", cached pointer cleared" : ""));
    ForgetTrackedBoards();
    return Orig(g_adLayerDtorOriginal, aLayer, aFlags);
}

void* SignLayerDtorSlot(void* aLayer, uint32_t aFlags)
{
    Cost cost(kCostSignLayerDtor);
    void* expected = aLayer;
    const bool cached = g_signLayer.compare_exchange_strong(expected, nullptr);
    Log(Fmt("street sign layer destroyed%s", cached ? ", cached pointer cleared" : ""));
    return Orig(g_signLayerDtorOriginal, aLayer, aFlags);
}

void PatchLayerDtorSlot(const char* aName, uintptr_t aVtableRva, uintptr_t aDtorRva, void* aDetour, LayerDtorFn* aOriginal)
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* slot = reinterpret_cast<uintptr_t*>(base + aVtableRva + kLayerDtorSlot);
    if (*slot != base + aDtorRva)
    {
        Log(Fmt("%s destructor slot: unexpected target - not game 2.5, not patched", aName));
        return;
    }
    DWORD old = 0;
    if (VirtualProtect(slot, sizeof(uintptr_t), PAGE_READWRITE, &old))
    {
        *aOriginal = reinterpret_cast<LayerDtorFn>(*slot);
        *slot = reinterpret_cast<uintptr_t>(aDetour);
        VirtualProtect(slot, sizeof(uintptr_t), old, &old);
        Log(Fmt("%s destructor slot: patched", aName));
    }
}

// A swap waits for the ad's next redraw, and only in-view ads are queued for one, so an ad that leaves view with a swap
// pending holds two textures. The game's leaving-view release frees both; an ad keeping its texture out of view keeps
// the one it shows and gives the pending one back here, once per release pass.
void DropOutOfViewSeconds(void* aLayer)
{
    Cost cost(kCostDropOutOfView);
    void* manager = g_manager.load();
    const auto* entries = Read<const uint8_t*>(aLayer, kLayerInstances);
    const uint32_t live = Read<uint32_t>(aLayer, kLayerInstanceCount);
    if (!manager || !entries)
    {
        return;
    }
    std::unordered_set<const void*> outOfView;
    for (uint32_t i = 0; i < live; ++i)
    {
        const auto* instance = Read<const uint8_t*>(entries, i * 16);
        if (instance && Read<uint32_t>(instance, kInstanceInView) == 0)
        {
            outOfView.insert(instance);
        }
    }
    if (void* signs = g_signLayer.load())
    {
        const auto* signEntries = Read<const uint8_t*>(signs, kLayerInstances);
        const uint32_t signLive = Read<uint32_t>(signs, kLayerInstanceCount);
        for (uint32_t i = 0; signEntries && i < signLive; ++i)
        {
            const auto* instance = Read<const uint8_t*>(signEntries, i * 16);
            if (instance && Read<uint32_t>(instance, kInstanceInView) == 0)
            {
                outOfView.insert(instance);
            }
        }
    }
    if (outOfView.empty())
    {
        return;
    }
    uint32_t dropped = 0;
    LockManager(manager);
    const auto* list = Read<const uint8_t*>(manager, kMgrBindings);
    const uint32_t count = Read<uint32_t>(manager, kMgrBindingCount);
    auto* freeList = Read<uint32_t*>(manager, kMgrFree);
    auto* freeCount = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(manager) + kMgrFreeCount);
    const uint32_t capacity = Read<uint32_t>(manager, kMgrFree + 8);
    const uint32_t textureCount = Read<uint32_t>(manager, kMgrTextureCount);
    for (uint32_t i = 0; list && freeList && i < count && count <= 8192; ++i)
    {
        auto* binding = Read<uint8_t*>(list, i * 16);
        if (!binding || !outOfView.count(Read<const void*>(binding, kBindRequester)))
        {
            continue;
        }
        auto* second = reinterpret_cast<int32_t*>(binding + kBindSecondIndex);
        if (*second >= 0 && static_cast<uint32_t>(*second) < textureCount && *freeCount < capacity)
        {
            freeList[(*freeCount)++] = static_cast<uint32_t>(*second);
            *second = -1;
            // The requester's waiting replacement goes too. ReplaceTexture (0x1406ffc90) returns before
            // ApplyReplacementTexture when the second index is -1, so a replacement left set is never applied, and the
            // texture tick skips every requester that has one: the ad would keep its old size for good.
            *reinterpret_cast<void**>(static_cast<uint8_t*>(const_cast<void*>(Read<const void*>(binding, kBindRequester))) +
                                     kRequesterReplacement) = nullptr;
            ++dropped;
        }
    }
    UnlockManager(manager);
    g_secondsDropped += dropped;
}

// Holds every out-of-view ad below the game's 120-tick release, so an ad stays live until its sector unloads. Only if the
// cap check could not be patched is there a cap (the layer's byte): then an in-view ad waiting at it takes the slot of an
// out-of-view ad, one past kOutOfViewTicks and farthest first, else the longest out of view.
void ReleaseOnDemand(void* aLayer)
{
    Cost cost(kCostReleaseOnDemand);
    const uint32_t live = Read<uint32_t>(aLayer, kLayerInstanceCount);
    const auto* entries = Read<const uint8_t*>(aLayer, kLayerInstances);
    if (!entries)
    {
        return;
    }
    std::vector<uint8_t*> out;
    for (uint32_t i = 0; i < live; ++i)
    {
        auto* instance = Read<uint8_t*>(entries, i * 16);
        if (instance && Read<uint32_t>(instance, kInstanceInView) == 0)
        {
            out.push_back(instance);
        }
    }
    size_t waiting = 0;
    {
        std::lock_guard<std::mutex> lock(g_wantMutex);
        waiting = g_wantSlot.size();
        g_wantSlot.clear();
    }
    const uint32_t cap = AdCap(aLayer);
    const size_t overCap = live > cap ? live - cap : 0;
    const size_t demand = (std::min)(waiting + overCap, out.size());
    const size_t release = demand;
    if (release > 0)
    {
        // Ticks are capped at kOutOfViewTicks for the order: every ad past the delay ranks the same, then by distance.
        // An ad with no readable position counts as near, so it is released last among its rank.
        struct Candidate
        {
            uint32_t ticks;
            float distance;
            uint8_t* instance;
        };
        std::vector<Candidate> order;
        order.reserve(out.size());
        for (auto* instance : out)
        {
            order.push_back({(std::min)(Read<uint32_t>(instance, kInstanceOutTicks), kOutOfViewTicks),
                             InstanceDistance(instance), instance});
        }
        std::partial_sort(order.begin(), order.begin() + release, order.end(), [](const Candidate& a, const Candidate& b) {
            return a.ticks != b.ticks ? a.ticks > b.ticks : a.distance > b.distance;
        });
        for (size_t i = 0; i < order.size(); ++i)
        {
            out[i] = order[i].instance;
            if (i < release && order[i].ticks < kOutOfViewTicks)
            {
                ++g_releasedUnderDelay;
            }
        }
        // The size each released ad holds, so it comes back at it.
        if (void* manager = g_manager.load())
        {
            const auto* textures = Read<const uint8_t*>(manager, kMgrTextures);
            const uint32_t textureCount = Read<uint32_t>(manager, kMgrTextureCount);
            std::vector<std::pair<const void*, uint32_t>> held;
            LockManager(manager);
            for (size_t i = 0; textures && i < release; ++i)
            {
                const int32_t index = HeldIndex(manager, out[i]);
                if (index >= 0 && static_cast<uint32_t>(index) < textureCount)
                {
                    held.emplace_back(out[i], TexTier(textures, static_cast<uint32_t>(index)));
                }
            }
            UnlockManager(manager);
            for (const auto& [instance, tier] : held)
            {
                RememberSize(instance, tier);
            }
        }
    }
    for (size_t i = 0; i < out.size(); ++i)
    {
        auto* ticks = reinterpret_cast<uint32_t*>(out[i] + kInstanceOutTicks);
        if (i < release)
        {
            *ticks = kReleaseAfterTicks;
        }
        else if (*ticks >= kReleaseAfterTicks)
        {
            *ticks = kReleaseAfterTicks - 1;
            ++g_releaseHeld;
        }
    }
    g_releasedOnDemand += static_cast<uint32_t>(demand);
}

// Diagnostics: whether an instance stands within the watch radius.
bool IsWatchedInstance(const uint8_t* aInstance)
{
    float p[3];
    if (g_watchRadius <= 0 || !aInstance || !InstancePosition(aInstance, p))
    {
        return false;
    }
    const float dx = p[0] - g_watch[0], dy = p[1] - g_watch[1], dz = p[2] - g_watch[2];
    return dx * dx + dy * dy + dz * dz <= g_watchRadius * g_watchRadius;
}

// Follows each instance that gave its texture up until it shows its own picture in view again, timing that wait.
// An instance no longer live is dropped: its pointer is never read again.
void UpdateLookBacks(void* aLayer, ULONGLONG aNow)
{
    {
        std::lock_guard<std::mutex> lock(g_releasedMutex);
        if (g_released.empty())
        {
            return;
        }
    }
    std::unordered_set<const void*> liveSet;
    void* layers[2] = {aLayer, g_signLayer.load()};
    for (void* layer : layers)
    {
        const auto* live = layer ? Read<const uint8_t*>(layer, kLayerInstances) : nullptr;
        const uint32_t liveCount = layer ? Read<uint32_t>(layer, kLayerInstanceCount) : 0;
        for (uint32_t k = 0; live && k < liveCount; ++k)
        {
            liveSet.insert(Read<const void*>(live, k * 16));
        }
    }
    std::lock_guard<std::mutex> lock(g_releasedMutex);
    for (auto it = g_released.begin(); it != g_released.end();)
    {
        const void* instance = it->first;
        ReleasedInstance& r = it->second;
        if (!liveSet.count(instance) || aNow - r.at > kReleasedForgetMs)
        {
            ++g_releasedGone;
            it = g_released.erase(it);
            continue;
        }
        const bool inView = Read<uint32_t>(instance, kInstanceInView) != 0;
        if (!inView)
        {
            if (r.inViewAt)
            {
                ++g_lookBackTurnedAway;
                r.inViewAt = 0;
            }
            ++it;
            continue;
        }
        if (!r.inViewAt)
        {
            r.inViewAt = aNow;
        }
        bool shown = false;
        {
            std::lock_guard<std::mutex> bindLock(g_bindMutex);
            auto bound = g_boundTexture.find(instance);
            shown = bound != g_boundTexture.end() && bound->second != 0;
        }
        const bool gaveUp = !shown && aNow - r.inViewAt > kLookBackGiveUpMs;
        if (shown || gaveUp)
        {
            const auto waited = static_cast<uint32_t>(aNow - r.inViewAt);
            if (waited > 0)
            {
                ++g_lookBackOnFallback;
            }
            if (IsWatchedInstance(static_cast<const uint8_t*>(instance)) && g_watchLines.fetch_add(1) < 2000)
            {
                Log(Fmt("watch: instance %p back in view after giving its texture up %llu ms before, on the fallback %u ms",
                        instance, static_cast<unsigned long long>(r.inViewAt - r.at), waited));
            }
            auto& samples = g_lookBackMs[r.pass < kPassCount ? r.pass : 0][r.tier < kScarceTiers ? 0 : 1];
            if (samples.size() < 4096)
            {
                samples.push_back(static_cast<uint32_t>(aNow - r.inViewAt));
            }
            if (gaveUp)
            {
                ++g_lookBackGaveUp;
            }
            it = g_released.erase(it);
            continue;
        }
        ++it;
    }
}

// Frees textures for the in-view ads refused one since the last pass. A free texture the ad can take is left to the
// game's next pick. Otherwise the out-of-view ad holding one of the size wanted gives it up, the farthest first; with
// none of that size, the nearest size the ad accepts. An ad with no readable position counts as near.
void ServeTextureDemand(void* aLayer)
{
    Cost cost(kCostServeDemand);
    void* manager = g_manager.load();
    std::vector<TextureDemand> wants;
    {
        std::lock_guard<std::mutex> lock(g_demandMutex);
        wants.reserve(g_demand.size());
        for (const auto& [key, demand] : g_demand)
        {
            wants.push_back(demand);
        }
        g_demand.clear();
    }
    if (!manager)
    {
        return;
    }
    const auto* textures = Read<const uint8_t*>(manager, kMgrTextures);
    const uint32_t textureCount = Read<uint32_t>(manager, kMgrTextureCount);
    const auto* freeList = Read<const uint32_t*>(manager, kMgrFree);
    const uint32_t freeCount = Read<uint32_t>(manager, kMgrFreeCount);
    uint32_t countTier[kTiers] = {}, freeTierNow[kTiers] = {}, lowWater[kTiers] = {};
    for (uint32_t i = 0; textures && i < textureCount; ++i)
    {
        ++countTier[(std::min)(TexTier(textures, i), static_cast<uint32_t>(kTiers - 1))];
    }
    for (uint32_t i = 0; textures && freeList && i < freeCount; ++i)
    {
        if (freeList[i] < textureCount)
        {
            ++freeTierNow[(std::min)(TexTier(textures, freeList[i]), static_cast<uint32_t>(kTiers - 1))];
        }
    }
    // A texture held back for a draw (DrawBeforeShow) returns to the free list within kHoldFrames: not a shortage.
    {
        std::lock_guard<std::mutex> lock(g_bindMutex);
        for (const auto& heldBack : g_heldTextures)
        {
            if (textures && heldBack.manager == manager && heldBack.index < textureCount)
            {
                ++freeTierNow[(std::min)(TexTier(textures, heldBack.index), static_cast<uint32_t>(kTiers - 1))];
            }
        }
    }
    // Under the tile budget every size comes from one page: what is free is what the page can cut, and there is no
    // fixed count per size to keep a share of free.
    bool tileLow = false;
    if (g_tileReady)
    {
        LockManager(manager);
        TileFreeBySize(manager, freeTierNow);
        {
            std::lock_guard<std::mutex> lock(g_tileMutex);
            tileLow = freeCount < kRecordReserve ||
                      TileFreePixels() * 100 < static_cast<uint64_t>(g_pageW) * g_pageH * kTileFreePercent;
        }
        UnlockManager(manager);
    }
    bool low = false;
    uint32_t target = 0;
    for (uint32_t s = 0; s < kTiers; ++s)
    {
        lowWater[s] = !g_tileReady && s >= kScarceTiers && countTier[s] >= kLowWaterSizeMin
                          ? (std::max)(1u, countTier[s] / kLowWaterShare)
                          : 0;
        target += lowWater[s];
        low = low || freeTierNow[s] < lowWater[s];
    }
    low = low || tileLow;
    g_lowWaterTarget = target;
    for (uint32_t seen = g_lowWaterFreeMin.load(); freeCount < seen && !g_lowWaterFreeMin.compare_exchange_weak(seen, freeCount);)
    {
    }
    const ULONGLONG nowMs = GetTickCount64();
    if (g_diagnostics)
    {
        UpdateLookBacks(aLayer, PlayMs());
    }
    const bool scarceDue = textures && nowMs - g_lastScarceScan.load() >= kScarceScanMs;
    if (wants.empty() && !low && !scarceDue)
    {
        return;
    }
    uint32_t freeTier[kTiers] = {};
    for (uint32_t i = 0; !g_tileReady && textures && freeList && i < freeCount; ++i)
    {
        if (freeList[i] < textureCount)
        {
            ++freeTier[(std::min)(TexTier(textures, freeList[i]), static_cast<uint32_t>(kTiers - 1))];
        }
    }
    for (uint32_t t = 0; g_tileReady && t < kTiers; ++t)
    {
        freeTier[t] = freeTierNow[t];
    }
    struct Holder
    {
        const uint8_t* handle; // the instance's handle in its layer's live list
        uint32_t tier;
        float distance;
        bool taken;
        bool sign;
        int32_t record;
    };
    std::vector<Holder> holders;
    std::unordered_map<const void*, int32_t> heldBy;
    uint32_t scarceNeed[kScarceTiers] = {};
    uint32_t scarceHold[kScarceTiers][kHoldKinds] = {};
    LockManager(manager);
    for (const auto& binding : ReadBindings(manager))
    {
        if (!binding.alive || binding.index < 0)
        {
            continue;
        }
        heldBy[binding.requester] = binding.index;
        if (!scarceDue || static_cast<uint32_t>(binding.index) >= textureCount)
        {
            continue;
        }
        const ReqClass kind = ClassOf(binding.requester);
        if (kind == kClassOther)
        {
            const uint32_t tier = TexTier(textures, static_cast<uint32_t>(binding.index));
            if (tier < kScarceTiers)
            {
                ++scarceHold[tier][kHoldOther];
            }
            continue;
        }
        const uint32_t tier = TexTier(textures, static_cast<uint32_t>(binding.index));
        const bool inView = Read<uint32_t>(binding.requester, kInstanceInViewEarly) != 0;
        if (tier < kScarceTiers)
        {
            ScarceHolder h = kHoldSign;
            if (kind == kClassAd)
            {
                h = inView ? kHoldAdInView
                           : Read<uint32_t>(binding.requester, kInstanceOutTicks) >= kOutOfViewTicks ? kHoldAdOutPast
                                                                                                     : kHoldAdOutEarly;
            }
            else if (kind == kClassScreen)
            {
                h = inView ? kHoldScreenInView : kHoldScreenOut;
            }
            ++scarceHold[tier][h];
        }
        // A swap already waiting (second index) is the game's own upgrade in progress.
        if (!inView || binding.second >= 0)
        {
            continue;
        }
        const uint32_t wanted = WantedTier(manager, binding.requester);
        if (wanted < kScarceTiers && wanted < tier && freeTierNow[wanted] == 0)
        {
            ++scarceNeed[wanted];
            ++g_scarceWant[wanted][kind];
        }
    }
    UnlockManager(manager);
    if (scarceDue)
    {
        for (uint32_t s = 0; s < kScarceTiers; ++s)
        {
            for (uint32_t h = 0; h < kHoldKinds; ++h)
            {
                g_scarceHolders[s][h] = scarceHold[s][h];
            }
        }
    }
    void* layers[2] = {aLayer, g_signLayer.load()};
    for (int l = 0; l < 2; ++l)
    {
        const auto* entries = layers[l] ? Read<const uint8_t*>(layers[l], kLayerInstances) : nullptr;
        const uint32_t live = layers[l] ? Read<uint32_t>(layers[l], kLayerInstanceCount) : 0;
        for (uint32_t i = 0; entries && i < live; ++i)
        {
            const auto* instance = Read<const uint8_t*>(entries, i * 16);
            if (!instance || Read<uint32_t>(instance, kInstanceInView) != 0)
            {
                continue;
            }
            auto it = heldBy.find(instance);
            if (it != heldBy.end() && static_cast<uint32_t>(it->second) < textureCount)
            {
                holders.push_back({entries + i * 16, TexTier(textures, static_cast<uint32_t>(it->second)), -1.0f, false,
                                   l == 1, it->second});
            }
        }
    }
    bool measured = false;
    auto measure = [&]() {
        if (measured)
        {
            return;
        }
        for (auto& holder : holders)
        {
            // A street sign has no readable position: it counts as near, so ads give first.
            holder.distance = holder.sign ? -1.0f : InstanceDistance(Read<const uint8_t*>(holder.handle, 0));
        }
        measured = true;
    };
    // Gives a holder's texture back to the free list. The ad is out of view, so the game binds nothing and its meshes
    // keep the texture just given away, which the next ad is drawn into: its fallback is bound now, with the bind
    // allowed for this one call.
    auto releaseHolder = [&](Holder& aHolder, ReleasePass aPass) {
        aHolder.taken = true;
        auto* loser = Read<uint8_t*>(aHolder.handle, 0);
        if (!aHolder.sign)
        {
            RememberSize(loser, aHolder.tier);
        }
        ++g_releasedBy[aPass][aHolder.tier < 8 ? aHolder.tier : 7];
        if (g_diagnostics && loser)
        {
            std::lock_guard<std::mutex> lock(g_releasedMutex);
            if (g_released.size() < 2048)
            {
                g_released[loser] = ReleasedInstance{PlayMs(), 0, static_cast<uint8_t>(aHolder.tier),
                                                     static_cast<uint8_t>(aPass)};
            }
        }
        if (g_diagnostics && loser && IsWatchedInstance(loser) && g_watchLines.fetch_add(1) < 2000)
        {
            Log(Fmt("watch: instance %p gives its %u px texture up to the %s pass, out-of-view ticks %u, in view %u, %.1f m",
                    loser, 2048u >> aHolder.tier, kPassNames[aPass < kPassCount ? aPass : 0],
                    Read<uint32_t>(loser, kInstanceOutTicks), Read<uint32_t>(loser, kInstanceInView), InstanceDistance(loser)));
        }
        Orig(g_releaseTextureOriginal, manager, aHolder.handle);
        if (loser && !Read<const void*>(loser, kRequesterTexture))
        {
            {
                std::lock_guard<std::mutex> lock(g_bindMutex);
                g_pendingBind.erase(loser);
                g_boundTexture[loser] = 0;
            }
            auto* allowed = loser + kInstanceBindAllowed;
            const uint8_t was = *allowed;
            *allowed = 1;
            Orig(aHolder.sign ? g_refreshSignOriginal : &BindAd, loser);
            *allowed = was;
            ++g_fallbackBound;
        }
        else
        {
            ++g_fallbackNotBound;
            // Its meshes were never cleared, so a look-back time would read 0.
            std::lock_guard<std::mutex> lock(g_releasedMutex);
            g_released.erase(loser);
        }
    };
    if (scarceDue)
    {
        g_lastScarceScan = nowMs;
        ++g_scarceScans;
        // How long the out-of-view tick lasts: one out-of-view ad followed through kTickProbeSpan ticks. The ad must still
        // be an out-of-view holder each time it is read, so a released or freed instance is never read.
        if (g_diagnostics)
        {
            const void* probed = nullptr;
            uint32_t probedTicks = 0;
            const void* fresh = nullptr;
            uint32_t freshTicks = 0;
            for (const auto& holder : holders)
            {
                const auto* instance = Read<const uint8_t*>(holder.handle, 0);
                if (!instance || holder.sign)
                {
                    continue;
                }
                const uint32_t ticks = Read<uint32_t>(instance, kInstanceOutTicks);
                if (instance == g_tickProbe.instance)
                {
                    probed = instance;
                    probedTicks = ticks;
                }
                else if (!fresh && ticks < 30)
                {
                    fresh = instance;
                    freshTicks = ticks;
                }
            }
            if (probed && probedTicks >= g_tickProbe.ticks + kTickProbeSpan)
            {
                g_msPerTick = static_cast<float>(nowMs - g_tickProbe.at) / static_cast<float>(probedTicks - g_tickProbe.ticks);
                g_tickProbe = {nullptr, 0, 0};
            }
            else if (!probed || probedTicks < g_tickProbe.ticks)
            {
                g_tickProbe = {fresh, freshTicks, nowMs};
            }
        }
        uint32_t freed = 0;
        for (uint32_t s = 0; s < kScarceTiers; ++s)
        {
            for (uint32_t n = 0; n < scarceNeed[s] && freed < kMaxScarceReleases; ++n)
            {
                measure();
                Holder* best = nullptr;
                for (auto& holder : holders)
                {
                    if (holder.taken || holder.sign || holder.tier != s)
                    {
                        continue;
                    }
                    const auto* instance = Read<const uint8_t*>(holder.handle, 0);
                    if (!instance || Read<uint32_t>(instance, kInstanceOutTicks) < kOutOfViewTicks)
                    {
                        continue;
                    }
                    if (!best || holder.distance > best->distance)
                    {
                        best = &holder;
                    }
                }
                if (!best)
                {
                    ++g_scarceNoneToGive[s];
                    break;
                }
                releaseHolder(*best, kPassScarce);
                ++freeTierNow[s];
                ++freeTier[s];
                ++freed;
                ++g_scarceReleased[s];
            }
        }
    }
    const ULONGLONG lowNow = nowMs;
    if (low && lowNow >= g_lowWaterBackoffUntil.load())
    {
        ++g_lowWaterPasses;
        measure();
        std::vector<Holder*> candidates;
        for (auto& holder : holders)
        {
            const auto* instance = Read<const uint8_t*>(holder.handle, 0);
            if (!holder.sign && instance && Read<uint32_t>(instance, kInstanceOutTicks) >= kOutOfViewTicks)
            {
                candidates.push_back(&holder);
            }
        }
        std::sort(candidates.begin(), candidates.end(), [](const Holder* a, const Holder* b) { return a->distance > b->distance; });
        uint32_t freed = 0;
        bool shortAfter = false;
        if (g_tileReady)
        {
            uint64_t freePixels = 0;
            {
                std::lock_guard<std::mutex> lock(g_tileMutex);
                freePixels = TileFreePixels();
            }
            const uint64_t want = static_cast<uint64_t>(g_pageW) * g_pageH * kTileFreePercent / 100;
            for (Holder* holder : candidates)
            {
                if ((freePixels >= want && freeCount + freed >= kRecordReserve) || freed >= kMaxLowWaterReleases)
                {
                    break;
                }
                if (holder->taken || holder->record < 0 || static_cast<uint32_t>(holder->record) >= g_tileIsPage.size() ||
                    !g_tileIsPage[holder->record])
                {
                    continue;
                }
                const uint64_t edge = kTopSize >> (std::min)(holder->tier, kLowestTier);
                releaseHolder(*holder, kPassLowWater);
                freePixels += edge * edge;
                ++freed;
                ++g_tileLowReleased;
            }
            shortAfter = freePixels < want || freeCount + freed < kRecordReserve;
        }
        for (uint32_t s = 0; !g_tileReady && s < kTiers; ++s)
        {
            for (Holder* holder : candidates)
            {
                if (freeTierNow[s] >= lowWater[s] || freed >= kMaxLowWaterReleases)
                {
                    break;
                }
                if (holder->taken || holder->tier != s)
                {
                    continue;
                }
                releaseHolder(*holder, kPassLowWater);
                ++freeTierNow[s];
                ++freeTier[s];
                ++freed;
            }
            shortAfter = shortAfter || freeTierNow[s] < lowWater[s];
        }
        g_lowWaterReleased += freed;
        if (shortAfter)
        {
            ++g_lowWaterShort;
            ++g_lowWaterBackoffs;
            g_lowWaterBackoffUntil = lowNow + kLowWaterBackoffMs;
        }
    }
    std::sort(wants.begin(), wants.end(), [](const auto& a, const auto& b) { return a.wanted < b.wanted; });
    size_t released = 0;
    for (const auto& want : wants)
    {
        ++(want.sign ? g_demandSigns : g_demandKind[want.kind < 3 ? want.kind : 0]);
        ++(want.sign ? g_totalSignsRefusedInView : g_totalRefusedInView);
        // As the game's pick: the smallest free texture at or above the wanted size, else the largest below it.
        int freeAt = -1;
        for (int t = static_cast<int>((std::min)(want.wanted, want.largestTier)); t >= 0 && freeAt < 0; --t)
        {
            if (freeTier[t])
            {
                freeAt = t;
            }
        }
        for (uint32_t t = want.wanted + 1; t <= want.largestTier && freeAt < 0; ++t)
        {
            if (freeTier[t])
            {
                freeAt = static_cast<int>(t);
            }
        }
        if (freeAt >= 0)
        {
            --freeTier[freeAt];
            ++g_demandFree;
            continue;
        }
        if (released >= kMaxPriorityReleases)
        {
            ++g_demandUnmet;
            g_tierNeededAt[(std::min)(want.wanted, static_cast<uint32_t>(kTiers - 1))] = GetTickCount64();
            continue;
        }
        // Under the tile budget a square of the wanted size frees only when every square in one block of that size is
        // given back: the block whose squares all belong to out-of-view ads past the delay, the fewest of them, is
        // cleared.
        if (g_tileReady)
        {
            measure();
            const uint32_t level = (std::min)(want.wanted, kLowestTier);
            struct Block
            {
                uint32_t held = 0;
                std::vector<Holder*> givers;
                float distance = 0.0f;
            };
            std::unordered_map<uint64_t, Block> blocks;
            {
                std::lock_guard<std::mutex> lock(g_tileMutex);
                for (uint32_t r = 0; r < g_tileOf.size(); ++r)
                {
                    if (g_tileOf[r] >= 0)
                    {
                        const uint32_t node = static_cast<uint32_t>(g_tileOf[r]);
                        const uint32_t nodeLevel = TileLevelOf(node);
                        ++blocks[TileBlockKey(node, nodeLevel < level ? nodeLevel : level)].held;
                    }
                }
                for (auto& holder : holders)
                {
                    const auto* instance = Read<const uint8_t*>(holder.handle, 0);
                    if (holder.taken || holder.sign || holder.record < 0 ||
                        static_cast<uint32_t>(holder.record) >= g_tileOf.size() || g_tileOf[holder.record] < 0 || !instance ||
                        Read<uint32_t>(instance, kInstanceOutTicks) < kOutOfViewTicks)
                    {
                        continue;
                    }
                    const uint32_t node = static_cast<uint32_t>(g_tileOf[holder.record]);
                    const uint32_t nodeLevel = TileLevelOf(node);
                    Block& block = blocks[TileBlockKey(node, nodeLevel < level ? nodeLevel : level)];
                    block.givers.push_back(&holder);
                    block.distance += holder.distance;
                }
            }
            Block* best = nullptr;
            for (auto& [key, block] : blocks)
            {
                if (block.givers.empty() || block.givers.size() != block.held ||
                    block.givers.size() > kMaxPriorityReleases - released)
                {
                    continue;
                }
                if (!best || block.givers.size() < best->givers.size() ||
                    (block.givers.size() == best->givers.size() && block.distance > best->distance))
                {
                    best = &block;
                }
            }
            if (!best)
            {
                ++g_demandUnmet;
                ++g_tileBlockNone;
                g_tierNeededAt[(std::min)(want.wanted, static_cast<uint32_t>(kTiers - 1))] = GetTickCount64();
                continue;
            }
            for (Holder* giver : best->givers)
            {
                releaseHolder(*giver, kPassDemand);
                ++released;
                ++g_tileBlockReleased;
            }
            ++g_tileBlockCleared;
            continue;
        }
        measure();
        Holder* best = nullptr;
        for (auto& holder : holders)
        {
            if (holder.taken || holder.tier > want.largestTier)
            {
                continue;
            }
            const auto* instance = Read<const uint8_t*>(holder.handle, 0);
            if (!instance || Read<uint32_t>(instance, kInstanceOutTicks) < kOutOfViewTicks)
            {
                continue;
            }
            if (!best)
            {
                best = &holder;
                continue;
            }
            const uint32_t gap = holder.tier > want.wanted ? holder.tier - want.wanted : want.wanted - holder.tier;
            const uint32_t bestGap = best->tier > want.wanted ? best->tier - want.wanted : want.wanted - best->tier;
            if (gap < bestGap || (gap == bestGap && holder.distance > best->distance))
            {
                best = &holder;
            }
        }
        if (!best)
        {
            ++g_demandUnmet;
            g_tierNeededAt[(std::min)(want.wanted, static_cast<uint32_t>(kTiers - 1))] = GetTickCount64();
            continue;
        }
        // An ad that already holds a texture takes only the size it wants: another size would ask again at once, and
        // every handover costs a redraw.
        if (want.kind == 1 && best->tier != want.wanted)
        {
            ++g_givenSkippedSize;
            g_tierNeededAt[(std::min)(want.wanted, static_cast<uint32_t>(kTiers - 1))] = GetTickCount64();
            continue;
        }
        releaseHolder(*best, kPassDemand);
        ++released;
        ++(best->tier == want.wanted ? g_givenSameSize : g_givenOtherSize);
        if (best->distance >= 0)
        {
            std::lock_guard<std::mutex> lock(g_demandMutex);
            if (g_givenDistances.size() < 65536)
            {
                g_givenDistances.push_back(best->distance);
            }
        }
    }
}

// Ad layer: textures first, then live slots. Street signs keep the game's no-release.
void ReleaseDetour(void* aLayer)
{
    Cost cost(kCostRelease);
    ++g_releaseCalls;
    if (!IsAdLayer(aLayer))
    {
        return;
    }
    DropOutOfViewSeconds(aLayer);
    ServeTextureDemand(aLayer);
    ReleaseOnDemand(aLayer);
    Orig(g_releaseOriginal, aLayer);
}

// Watch lines for the ad a watched slot is given, and for the first redraw after it: which ad was asked for, and
// how long its texture waited to be drawn.
std::string AdName(uint64_t aId)
{
    RED4ext::CName key;
    auto* db = RED4ext::TweakDB::Get();
    if (db && db->TryGetValue(RED4ext::TweakDBID(RED4ext::TweakDBID(aId), ".localizationKey"), key) && !key.IsNone())
    {
        return key.ToString();
    }
    return "?";
}

void NoteWatchedAd(const void* aWrapper, uint64_t aAd, bool aKept)
{
    const auto block = Read<const uint32_t*>(aWrapper, kWrapperNodeRef);
    const auto* node = Read<const uint8_t*>(aWrapper, kWrapperNode);
    if (!node || !block || *block == 0 || !IsWatched(node))
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_watchAdMutex);
        g_watchAdSetAt[aWrapper] = PlayMs();
    }
    if (g_watchLines.fetch_add(1) < 2000)
    {
        Log(Fmt("watch: node (%.1f, %.1f, %.1f) ad %s (%016llx)%s", Read<float>(node, kNodePosition),
                Read<float>(node, kNodePosition + 4), Read<float>(node, kNodePosition + 8), AdName(aAd).c_str(),
                static_cast<unsigned long long>(aAd), aKept ? ", chosen by this mod over the game's pick" : ""));
    }
}

// AdvertisementWidgetNodeInstanceWrapper::TrySetRandomContentFromTweak: the ad a node slot shows next.
using SetAdFn = bool (*)(void*, const uint64_t*);
SetAdFn g_setAdOriginal = nullptr;

// An ad node's position, a quarter metre per step, and its rotation, as one key, so two ads back to back
// on one kiosk stay apart. 0 when the node cannot be read.
// An ad component's world position and rotation as a place key, from entIPlacedComponent::worldTransform (+0xE0:
// three 17-bit fixed-point int32s, then the quaternion at +0xF0), or localTransform (+0xC0, the same layout) when the
// world transform is not set. 0 when the wrapped object is not an ad component, or when the position is within 50 m
// of the origin on both axes, which reads as a position local to its entity.
const build::Address kAdComponentVtableRvaKey{0x304d270, 0x46d7598};
constexpr size_t kComponentTransformKey = 0xC0;
uint64_t ComponentPlaceKey(const void* aWrapper, bool aCount = true)
{
    const auto block = Read<const uint32_t*>(aWrapper, kWrapperNodeRef);
    const auto* target = Read<const uint8_t*>(aWrapper, kWrapperNode);
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!target || !block || *block == 0 || Read<uintptr_t>(target, 0) != base + kAdComponentVtableRvaKey)
    {
        return 0;
    }
    size_t transform = kComponentTransformKey + 0x20; // worldTransform
    if (std::abs(Read<int32_t>(target, transform)) < 50 * 131072 && std::abs(Read<int32_t>(target, transform + 4)) < 50 * 131072)
    {
        transform = kComponentTransformKey;
    }
    const int32_t fx = Read<int32_t>(target, transform), fy = Read<int32_t>(target, transform + 4),
                  fz = Read<int32_t>(target, transform + 8);
    if (std::abs(fx) < 50 * 131072 && std::abs(fy) < 50 * 131072)
    {
        if (aCount)
        {
            ++g_componentLocalOnly;
        }
        return 0;
    }
    auto step = [](int32_t v) { return static_cast<uint64_t>((v / 32768) & 0x1FFFFF); }; // a quarter metre a step
    uint64_t key = step(fx) << 42 | step(fy) << 21 | step(fz);
    for (int i = 0; i < 4; ++i)
    {
        const uint64_t q = static_cast<uint64_t>(std::lround(Read<float>(target, transform + 0x10 + i * 4) * 64.0f) & 0xFF);
        key ^= (q * 0x9E3779B97F4A7C15ull) >> (i * 8);
    }
    return key | 1ull << 63 | 1ull << 62; // bit 62 keeps component keys apart from node keys
}

uint64_t PlaceKey(const void* aWrapper)
{
    const auto block = Read<const uint32_t*>(aWrapper, kWrapperNodeRef);
    const auto* node = Read<const uint8_t*>(aWrapper, kWrapperNode);
    if (!node || !block || *block == 0)
    {
        return 0;
    }
    auto step = [](float v) { return static_cast<uint64_t>(static_cast<int64_t>(std::lround(v * 4.0f)) & 0x1FFFFF); };
    uint64_t key = 1ull << 63 | step(Read<float>(node, kNodePosition)) << 42 |
                   step(Read<float>(node, kNodePosition + 4)) << 21 | step(Read<float>(node, kNodePosition + 8));
    for (int i = 0; i < 4; ++i)
    {
        const uint64_t q = static_cast<uint64_t>(std::lround(Read<float>(node, kNodeOrientation + i * 4) * 64.0f) & 0xFF);
        key ^= (q * 0x9E3779B97F4A7C15ull) >> (i * 8);
    }
    return key | 1ull << 63;
}

// An ad instance's place: its first board's node or component key, 0 when neither is readable.
uint64_t InstancePlaceKey(const void* aInstance)
{
    const auto* list = Read<const uint8_t*>(aInstance, kInstanceWrappersEarly);
    if (!list || Read<uint32_t>(aInstance, kInstanceWrapperCountEarly) == 0)
    {
        return 0;
    }
    const auto* wrapper = Read<const uint8_t*>(list, 0);
    if (!wrapper)
    {
        return 0;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const uintptr_t vtable = Read<uintptr_t>(wrapper, 0);
    return vtable == base + kNodeWrapperVtableRvaEarly        ? PlaceKey(wrapper)
           : vtable == base + kComponentWrapperVtableRvaEarly ? ComponentPlaceKey(wrapper, false)
                                                               : 0;
}

// Remembers the size an ad held when a pass took its texture or its live slot, by place.
void RememberSize(const void* aInstance, uint32_t aTier)
{
    const uint64_t key = aInstance && aTier <= kLowestTier ? InstancePlaceKey(aInstance) : 0;
    if (!key)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(g_rememberMutex);
    if (g_rememberedSize.size() > 8192)
    {
        g_rememberedSize.clear();
    }
    g_rememberedSize[key] = RememberedSize{aTier, GetTickCount64()};
}

// The size an ad held at its place within kRememberMs, or kTiers when none.
uint32_t RememberedTier(const void* aInstance)
{
    const uint64_t key = InstancePlaceKey(aInstance);
    if (!key)
    {
        return kTiers;
    }
    std::lock_guard<std::mutex> lock(g_rememberMutex);
    auto it = g_rememberedSize.find(key);
    if (it == g_rememberedSize.end())
    {
        return kTiers;
    }
    if (GetTickCount64() - it->second.at > kRememberMs)
    {
        g_rememberedSize.erase(it);
        return kTiers;
    }
    return it->second.tier;
}

// Counts an ad board by its place, node or component; the wrapper vtable says which.
void NoteBoard(const void* aWrapper)
{
    if (!aWrapper)
    {
        return;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const uintptr_t vtable = Read<uintptr_t>(aWrapper, 0);
    uint64_t key = 0;
    if (vtable == base + kNodeWrapperVtableRvaEarly)
    {
        key = PlaceKey(aWrapper);
    }
    else if (vtable == base + kComponentWrapperVtableRvaEarly)
    {
        key = ComponentPlaceKey(aWrapper, false);
    }
    else
    {
        ++g_boardsUnknownKind;
        return;
    }
    std::lock_guard<std::mutex> lock(g_boardMutex);
    if (key)
    {
        g_boardsSeen.insert(key);
        g_boardsWindow.insert(key);
    }
    else
    {
        g_localBoardsSeen.insert(aWrapper);
        g_localBoardsWindow.insert(aWrapper);
    }
}

// Static ad records and their _Animated twins. A pick of an _Animated record with no layout file goes to the static ad
// (kBrokenTwins) whether AnimatedAds is on or not.
constexpr std::pair<const char*, const char*> kAnimatedTwins[] = {
    {"Adverts.Abydos", "Adverts.Abydos_Animated"},
    {"Adverts.All_Foods_2", "Adverts.All_Foods_2_Animated"},
    {"Adverts.All_World_Insurance", "Adverts.All_World_Insurance_Animated"},
    {"Adverts.Arasaka", "Adverts.Arasaka_animated"},
    {"Adverts.Avante", "Adverts.Avante_Animated"},
    {"Adverts.Broseph", "Adverts.Broseph_Animated"},
    {"Adverts.Caliente", "Adverts.Caliente_Animated"},
    {"Adverts.Chromanticore", "Adverts.Chromanticore_Animated"},
    {"Adverts.Cirrus", "Adverts.Cirrus_Animated"},
    {"Adverts.Dynalar", "Adverts.Dynalar_Animated"},
    {"Adverts.Foreign_Body", "Adverts.Foreign_Body_Animated"},
    {"Adverts.Khalil", "Adverts.Khalil_Animated"},
    {"Adverts.Matapang_coffee", "Adverts.Matapang_coffee_animated"},
    {"Adverts.Milfgaard", "Adverts.Milfgaard_Animated"},
    {"Adverts.Moore", "Adverts.Moore_Animated"},
    {"Adverts.Mr_Stud", "Adverts.Mr_Stud_Animated"},
    {"Adverts.Mr_Whitey", "Adverts.Mr_Whitey_Animated"},
    {"Adverts.Naranjita", "Adverts.Naranjita_Animated"},
    {"Adverts.Nicola", "Adverts.Nicola_Animated"},
    {"Adverts.Orgiatic", "Adverts.Orgiatic_Animated"},
    {"Adverts.Sasha_Devon", "Adverts.Sasha_Devon_Animated"},
    {"Adverts.Slaughter_House", "Adverts.Slaughter_House_Animated"},
    {"Adverts.Sojasil", "Adverts.Sojasil_Animated"},
    {"Adverts.Speed_Loans", "Adverts.Speed_Loans_Animated"},
    {"Adverts.Squirtaquisitor", "Adverts.Squirtaquisitor_Animated"},
    {"Adverts.The_Big_Eat_Show", "Adverts.The_Big_Eat_Show_Animated"},
    {"Adverts.Thrud", "Adverts.Thrud_Animated"},
    {"Adverts.Tiancha", "Adverts.Tiancha_Animated"},
    {"Adverts.Us_Cracks", "Adverts.Us_Cracks_Animated"},
    {"Adverts.Watson_Whore", "Adverts.Watson_Whore_Animated"},
    {"Adverts.Wet_Dream", "Adverts.Wet_Dream_Animated"},
    {"Adverts.allfoods_family", "Adverts.allfoods_family_Animated"},
    {"Adverts.allfoods_meat", "Adverts.allfoods_meat_Animated"},
    {"Adverts.arasaka_soldier", "Adverts.arasaka_soldier_Animated"},
    {"Adverts.biotechnica", "Adverts.biotechnica_Animated"},
    {"Adverts.blastdance", "Adverts.blastdance_Animated"},
    {"Adverts.bodyimplants", "Adverts.bodyimplants_Animated"},
    {"Adverts.bolshevik", "Adverts.bolshevik_Animated"},
    {"Adverts.bottomsup", "Adverts.bottomsup_Animated"},
    {"Adverts.budget_arms01", "Adverts.budget_arms01_Animated"},
    {"Adverts.budget_arms2", "Adverts.budget_arms2_Animated"},
    {"Adverts.burrito", "Adverts.burrito_Animated"},
    {"Adverts.champaradise", "Adverts.champaradise_Animated"},
    {"Adverts.combatcab", "Adverts.combatcab_Animated"},
    {"Adverts.combatcab2", "Adverts.combatcab2_Animated"},
    {"Adverts.darra", "Adverts.darra_Animated"},
    {"Adverts.delamain", "Adverts.delamain_Animated"},
    {"Adverts.eji", "Adverts.eji_Animated"},
    {"Adverts.elguapo", "Adverts.elguapo_Animated"},
    {"Adverts.fuyutsuki_boombox", "Adverts.fuyutsuki_boombox_Animated"},
    {"Adverts.gomorrah", "Adverts.gomorrah_Animated"},
    {"Adverts.jinguji_street", "Adverts.jinguji_street_Animated"},
    {"Adverts.joe_tiel", "Adverts.joe_tiel_Animated"},
    {"Adverts.kangtao", "Adverts.kangtao_Animated"},
    {"Adverts.kthenry", "Adverts.kthenry_Animated"},
    {"Adverts.lizzies", "Adverts.lizzies_animated"},
    {"Adverts.malorian", "Adverts.malorian_Animated"},
    {"Adverts.moonchies", "Adverts.moonchies_Animated"},
    {"Adverts.nightcorp", "Adverts.nightcorp_Animated"},
    {"Adverts.northoak", "Adverts.northoak_Animated"},
    {"Adverts.peralez_vote", "Adverts.peralez_vote_Animated"},
    {"Adverts.rayfield", "Adverts.rayfield_Animated"},
    {"Adverts.rcs", "Adverts.rcs_Animated"},
    {"Adverts.real_water", "Adverts.real_water_Animated"},
    {"Adverts.relic_arasaka", "Adverts.relic_arasaka_Animated"},
    {"Adverts.sandblast", "Adverts.sandblast_Animated"},
    {"Adverts.schade", "Adverts.schade_Animated"},
    {"Adverts.somalia", "Adverts.somalia_Animated"},
    {"Adverts.sudo", "Adverts.sudo_Animated"},
    {"Adverts.techtronika", "Adverts.techtronika_Animated"},
    {"Adverts.televangelist", "Adverts.televangelist_Animated"},
    {"Adverts.uscracks2", "Adverts.uscracks2_Animated"},
};
constexpr std::pair<const char*, const char*> kBrokenTwins[] = {
    {"Adverts.Vargas_Animated", "Adverts.Vargas"},
    {"Adverts.tampons_animated", "Adverts.tampons"},
};

// Finished ads no ad group of the game lists, so no board ever shows them. UnusedAds adds each to the city-wide group and to
// its own district groups. Most of the game's ads are in 4 to 6 district groups: an ad in all of them comes up more than any
// other. A board whose shape an ad has no layout for skips it, as for any listed ad. Football has only the 3.3x1 layout, so
// its districts are ones with many boards of that shape.
struct UnusedAd
{
    const char* name;
    std::array<const char*, 5> districts;
};
constexpr UnusedAd kUnusedAds[] = {
    {"Adverts.football_animated",
     {"Adverts.SantoDomingo", "Adverts.Rancho", "Adverts.VistaDelRay", "Adverts.CharterHill", "Adverts.Glen"}},
    {"Adverts.skull_Animated",
     {"Adverts.NorthIndustrial", "Adverts.Kabuki", "Adverts.LittleChina", "Adverts.SantoDomingo", "Adverts.Glen"}},
};

// TestPattern: the ads shown on every board in place of the game's, a still one and a moving one. Their files are in the
// plugin's own archive.
constexpr const char* kPatternStill = "Adverts.advert_resolution_test_pattern";
constexpr const char* kPatternMoving = "Adverts.advert_resolution_test_pattern_animated";

// Makes an ad record for a layout file, unless one by that name exists. Runs when the game enters its running state: after
// TweakXL, before any board loads. A record reads its flats as it is created, so they go in first. Each shape's record,
// aShapeId + shape, names the layout aItem + shape.
bool AddAdRecord(const char* aAd, const std::string& aShapeId, const std::string& aItem, const std::vector<std::string>& aShapes,
                 const char* aFile)
{
    auto* db = RED4ext::TweakDB::Get();
    auto* rtti = RED4ext::CRTTISystem::Get();
    const RED4ext::TweakDBID ad(aAd);
    if (!db || !rtti || db->GetRecord(ad))
    {
        return false;
    }
    const auto set = [db](RED4ext::TweakDBID aFlat, const RED4ext::CStackType& aValue) {
        const int32_t offset = db->CreateFlatValue(aValue);
        if (offset < 0)
        {
            return false;
        }
        aFlat.SetTDBOffset(offset);
        db->AddFlat(aFlat);
        return true;
    };
    const auto copy = [db](RED4ext::TweakDBID aFlat, RED4ext::TweakDBID aFrom) {
        const auto* value = db->GetFlatValue(aFrom);
        if (!value)
        {
            return false;
        }
        aFlat.SetTDBOffset(value->ToTDBOffset());
        db->AddFlat(aFlat);
        return true;
    };
    const auto typeOf = [db](const char* aFlat) -> RED4ext::CBaseRTTIType* {
        auto* value = db->GetFlatValue(RED4ext::TweakDBID(aFlat));
        return value ? value->GetValue().type : nullptr;
    };
    auto* nameType = typeOf("Adverts.skull_16x9.libraryName");
    auto* listType = typeOf("Adverts.skull_Animated.definitions");
    auto* fileType = typeOf("Adverts.skull_Animated.resource");
    auto* adType = rtti->GetType("gamedataAdvertisement_Record");
    auto* shapeType = rtti->GetType("gamedataAdvertisementFormatDef_Record");
    if (!nameType || !listType || !fileType || !adType || !shapeType || nameType->GetName() != RED4ext::CName("String"))
    {
        return false;
    }
    RED4ext::DynArray<RED4ext::TweakDBID> shapes;
    for (const std::string& shape : aShapes)
    {
        const RED4ext::TweakDBID id(aShapeId + shape), like("Adverts.skull_" + shape);
        if (db->GetRecord(id)) // two ads can share their shapes
        {
            shapes.PushBack(id);
            continue;
        }
        RED4ext::CString item((aItem + shape).c_str());
        if (!copy(RED4ext::TweakDBID(id, ".format"), RED4ext::TweakDBID(like, ".format")) ||
            !copy(RED4ext::TweakDBID(id, ".localizationKeyOverride"), RED4ext::TweakDBID(like, ".localizationKeyOverride")) ||
            !set(RED4ext::TweakDBID(id, ".libraryName"), {nameType, &item}) || !db->CreateRecord(id, shapeType))
        {
            return false;
        }
        shapes.PushBack(id);
    }
    RED4ext::ResourceAsyncReference<RED4ext::CResource> file;
    file.path = aFile;
    return copy(RED4ext::TweakDBID(ad, ".localizationKey"), RED4ext::TweakDBID("Adverts.skull_Animated.localizationKey")) &&
           set(RED4ext::TweakDBID(ad, ".definitions"), {listType, &shapes}) &&
           set(RED4ext::TweakDBID(ad, ".resource"), {fileType, &file}) && db->CreateRecord(ad, adType);
}

bool AddPatternRecords()
{
    const std::vector<std::string> shapes{"1x1", "4x3", "16x9", "21x9", "3_3x1", "3x4", "9x16", "9x21", "1x3_3"};
    const std::string shape = std::string(kPatternStill) + "_";
    const bool still = AddAdRecord(kPatternStill, shape, "test_pattern_", shapes,
                                   "spuddeh\\advert_resolution\\test_pattern\\test_pattern.inkwidget");
    return AddAdRecord(kPatternMoving, shape, "test_pattern_", shapes,
                       "spuddeh\\advert_resolution\\test_pattern\\test_pattern_animated.inkwidget") && still;
}

// TestPattern for the pictures that are not ads: the far-away stand-ins and the district pictures. Every picture the game has
// loaded, from its own file or packed with a city block, goes to the graphics card here with its path and its pixels in memory. The
// pattern is painted into the screen areas of the known ones first. A change of the setting reaches pictures loaded after it.
constexpr Target kUploadTexture{"CRenderInterface::UploadBlobTexture", 0x625528,
                                {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7c, 0x24, 0x18,
                                 0x55}};
constexpr size_t kBlobWidth = 0x34, kBlobHeight = 0x36; // uint16
constexpr size_t kBlobMips = 0x4E;                      // uint8
constexpr size_t kBlobData = 0x98;                      // pointer to the pixel buffer: data, then uint32 size at +0x8
using UploadTextureFn = void* (*)(void*, void*, const uint64_t*, void* const*, const void*);
UploadTextureFn g_uploadTextureOriginal = nullptr;
std::atomic<uint32_t> g_patternPictures{0}, g_patternPicturesOdd{0}; // since the last summary
std::atomic<uint64_t> g_patternPaintTicks{0}, g_patternPaintMost{0}; // performance counter ticks, all pictures and the slowest one
void* UploadTextureDetour(void* aRender, void* aOut, const uint64_t* aSource, void* const* aBlob, const void* aSetup)
{
    if (g_testPattern && aSource && aBlob && *aBlob)
    {
        const void* blob = *aBlob;
        if (const auto* buffer = Read<const void*>(blob, kBlobData))
        {
            LARGE_INTEGER before, after;
            QueryPerformanceCounter(&before);
            const int painted = pattern::Paint(*aSource, Read<uint8_t*>(buffer, 0), Read<uint32_t>(buffer, 8),
                                               Read<uint16_t>(blob, kBlobWidth), Read<uint16_t>(blob, kBlobHeight),
                                               Read<uint8_t>(blob, kBlobMips));
            QueryPerformanceCounter(&after);
            const uint64_t ticks = static_cast<uint64_t>(after.QuadPart - before.QuadPart);
            g_patternPaintTicks += ticks;
            uint64_t most = g_patternPaintMost.load();
            while (ticks > most && !g_patternPaintMost.compare_exchange_weak(most, ticks))
            {
            }
            g_patternPictures += painted > 0 ? 1 : 0;
            if (painted < 0 && g_patternPicturesOdd.fetch_add(1) < 10 && g_diagnostics)
            {
                Log(Fmt("test pattern: picture %016llx not painted: %u bytes, %ux%u, %u mips", static_cast<unsigned long long>(*aSource),
                        Read<uint32_t>(buffer, 8), Read<uint16_t>(blob, kBlobWidth), Read<uint16_t>(blob, kBlobHeight), Read<uint8_t>(blob, kBlobMips)));
            }
        }
    }
    return g_uploadTextureOriginal(aRender, aOut, aSource, aBlob, aSetup);
}

// One board in three moves, always the same ones: the choice comes from the board's place.
uint64_t PatternFor(uint64_t aPlace)
{
    uint64_t mix = aPlace * 0x9E3779B97F4A7C15ull;
    mix ^= mix >> 32;
    return RED4ext::TweakDBID(aPlace && g_animatedAds && mix % 3 == 0 ? kPatternMoving : kPatternStill).value;
}

// Icon America's 3.3x1 layout has a space after its shape and after its layout name in the game's data, so no board finds
// it and the ad is never shown on that shape. Takes the spaces off. A mod that has corrected them already is left alone.
bool FixIconAmericaWide()
{
    auto* db = RED4ext::TweakDB::Get();
    const RED4ext::TweakDBID shape("Adverts.iconamerica_3_3x1");
    bool changed = false;
    for (const char* field : {".format", ".libraryName"})
    {
        RED4ext::TweakDBID flat(shape, field);
        auto* value = db ? db->GetFlatValue(flat) : nullptr;
        if (!value)
        {
            continue;
        }
        const RED4ext::CStackType now = value->GetValue();
        const bool isName = now.type && now.type->GetName() == RED4ext::CName("CName");
        if (!now.value || (!isName && (!now.type || now.type->GetName() != RED4ext::CName("String"))))
        {
            continue;
        }
        const char* raw = isName ? static_cast<RED4ext::CName*>(now.value)->ToString()
                                 : static_cast<RED4ext::CString*>(now.value)->c_str();
        std::string text(raw ? raw : "");
        if (text.empty() || text.back() != ' ')
        {
            continue;
        }
        text.erase(text.find_last_not_of(' ') + 1);
        RED4ext::CName name = RED4ext::CNamePool::Add(text.c_str());
        RED4ext::CString string(text.c_str());
        const int32_t offset = db->CreateFlatValue({now.type, isName ? static_cast<void*>(&name) : static_cast<void*>(&string)});
        if (offset < 0)
        {
            continue;
        }
        db->RemoveFlat(flat); // AddFlat leaves a flat that exists as it is
        flat.SetTDBOffset(offset);
        changed = db->AddFlat(flat) || changed;
    }
    return changed && db->UpdateRecord(shape);
}

// Some ads have two layouts stored under each other's shape, so each is drawn stretched on the other's boards: the layout
// named 21x9 is 1024x310 and the one named 3_3x1 is 1024x439. Exchanges the two shapes' formats. An ad whose formats are
// not the game's is left alone: a mod has changed it.
uint32_t FixSwappedShapes()
{
    struct Pair
    {
        const char *a, *formatA, *b, *formatB;
    };
    static constexpr Pair pairs[] = {
        {"Adverts.combatcab_21x9", "Format_21x9", "Adverts.combatcab_33x10", "Format_3_3x1"},
        {"Adverts.combatcab_9x16", "Format_9x16", "Adverts.combatcab_3x4", "Format_3x4"},
        {"Adverts.matapang_coffee_4x3", "Format_4x3", "Adverts.matapang_coffee_16x9", "Format_16x9"},
        {"Adverts.budget_arms01_9x16", "Format_9x16", "Adverts.budget_arms01_3x4", "Format_3x4"},
    };
    auto* db = RED4ext::TweakDB::Get();
    if (!db)
    {
        return 0;
    }
    const auto is = [](const RED4ext::CStackType& aValue, const char* aFormat) {
        return aValue.value && aValue.type && aValue.type->GetName() == RED4ext::CName("String") &&
               std::strcmp(static_cast<RED4ext::CString*>(aValue.value)->c_str(), aFormat) == 0;
    };
    uint32_t swapped = 0;
    for (const auto& pair : pairs)
    {
        const RED4ext::TweakDBID a(pair.a), b(pair.b);
        RED4ext::TweakDBID flatA(a, ".format"), flatB(b, ".format");
        auto *valueA = db->GetFlatValue(flatA), *valueB = db->GetFlatValue(flatB);
        if (!valueA || !valueB || !is(valueA->GetValue(), pair.formatA) || !is(valueB->GetValue(), pair.formatB))
        {
            continue;
        }
        const int32_t offsetA = valueA->ToTDBOffset(), offsetB = valueB->ToTDBOffset();
        db->RemoveFlat(flatA); // AddFlat leaves a flat that exists as it is
        db->RemoveFlat(flatB);
        flatA.SetTDBOffset(offsetB);
        flatB.SetTDBOffset(offsetA);
        const bool added = db->AddFlat(flatA) && db->AddFlat(flatB);
        swapped += added && db->UpdateRecord(a) && db->UpdateRecord(b) ? 1 : 0;
    }
    return swapped;
}

bool OnGameRunning(RED4ext::CGameApplication*)
{
    Log(Fmt("ads with two shapes swapped: %u of 4 corrected", FixSwappedShapes()));
    Log(FixIconAmericaWide() ? "Icon America 3.3x1: names corrected" : "Icon America 3.3x1: nothing to correct");
    Log(AddPatternRecords() ? "test pattern ad records: made" : "test pattern ad records: could not be made");
    return true;
}

// District trigger polygons (tools/gen_ad_districts.py) and the ad group each district's boards use.
struct AdDistrict
{
    const char* name;
    const char* group; // nullptr: the district has no ad group
    const float (*points)[2];
    size_t count;
};
#include "AdDistricts.inc"

// The ad group for a board at world (x, y): the group of the smallest district area holding the point, 0 when the
// point is in no area or the area has no group.
uint64_t DistrictGroupAt(float aX, float aY)
{
    struct Box
    {
        float minX, minY, maxX, maxY;
        uint64_t group;
    };
    static const auto boxes = [] {
        std::vector<Box> out;
        for (const auto& d : kAdDistricts)
        {
            Box b{FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX, d.group ? RED4ext::TweakDBID(d.group).value : 0};
            for (size_t i = 0; i < d.count; ++i)
            {
                b.minX = (std::min)(b.minX, d.points[i][0]);
                b.minY = (std::min)(b.minY, d.points[i][1]);
                b.maxX = (std::max)(b.maxX, d.points[i][0]);
                b.maxY = (std::max)(b.maxY, d.points[i][1]);
            }
            out.push_back(b);
        }
        return out;
    }();
    for (size_t k = 0; k < boxes.size(); ++k)
    {
        const Box& b = boxes[k];
        if (aX < b.minX || aX > b.maxX || aY < b.minY || aY > b.maxY)
        {
            continue;
        }
        const auto& d = kAdDistricts[k];
        bool in = false;
        for (size_t i = 0, j = d.count - 1; i < d.count; j = i++)
        {
            const float xi = d.points[i][0], yi = d.points[i][1], xj = d.points[j][0], yj = d.points[j][1];
            if ((yi > aY) != (yj > aY) && aX < (xj - xi) * (aY - yi) / (yj - yi) + xi)
            {
                in = !in;
            }
        }
        if (in)
        {
            return b.group;
        }
    }
    return 0;
}

// Still ads other mods add and their animated versions, found by name: the still ad's id with _Animated or _animated on the
// end. GroupAds adds the pairs of every list it reads.
std::mutex g_addedTwinMutex;
std::unordered_map<uint64_t, uint64_t> g_addedTwins;  // still -> animated
std::unordered_map<uint64_t, uint64_t> g_addedStills; // animated -> still

void NoteAddedTwin(uint64_t aAd)
{
    static const auto known = [] {
        std::unordered_set<uint64_t> out;
        for (const auto& [from, to] : kAnimatedTwins)
        {
            out.insert({RED4ext::TweakDBID(from).value, RED4ext::TweakDBID(to).value});
        }
        for (const auto& [from, to] : kBrokenTwins)
        {
            out.insert({RED4ext::TweakDBID(from).value, RED4ext::TweakDBID(to).value});
        }
        return out;
    }();
    auto* db = RED4ext::TweakDB::Get();
    if (!db || known.count(aAd))
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_addedTwinMutex);
        if (g_addedTwins.count(aAd))
        {
            return;
        }
    }
    for (const char* ending : {"_Animated", "_animated"})
    {
        const RED4ext::TweakDBID twin(RED4ext::TweakDBID(aAd), ending);
        if (!db->GetRecord(twin))
        {
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(g_addedTwinMutex);
            g_addedTwins[aAd] = twin.value;
            g_addedStills[twin.value] = aAd;
        }
        if (g_diagnostics)
        {
            Log(Fmt("ad pair found by name: %s (%016llx) and %016llx", AdName(aAd).c_str(), static_cast<unsigned long long>(aAd),
                    static_cast<unsigned long long>(twin.value)));
        }
        return;
    }
}

uint64_t AddedTwin(const std::unordered_map<uint64_t, uint64_t>& aPairs, uint64_t aAd)
{
    std::lock_guard<std::mutex> lock(g_addedTwinMutex);
    const auto it = aPairs.find(aAd);
    return it != aPairs.end() ? it->second : 0;
}

// The id a pick should try first in place of aAd, or 0 to keep it. aAnimated says the id is an _Animated twin.
uint64_t AdReplacement(uint64_t aAd, bool& aAnimated)
{
    aAnimated = false;
    static const auto table = [] {
        std::unordered_map<uint64_t, uint64_t> animated, broken;
        for (const auto& [from, to] : kAnimatedTwins)
        {
            animated[RED4ext::TweakDBID(from).value] = RED4ext::TweakDBID(to).value;
        }
        for (const auto& [from, to] : kBrokenTwins)
        {
            broken[RED4ext::TweakDBID(from).value] = RED4ext::TweakDBID(to).value;
        }
        return std::make_pair(animated, broken);
    }();
    if (auto it = table.second.find(aAd); it != table.second.end())
    {
        return it->second;
    }
    if (g_animatedAds)
    {
        if (auto it = table.first.find(aAd); it != table.first.end())
        {
            aAnimated = true;
            return it->second;
        }
        if (const uint64_t twin = AddedTwin(g_addedTwins, aAd))
        {
            aAnimated = true;
            return twin;
        }
    }
    return 0;
}

// The static record of an ad with an animated twin (either id), else the id itself: an ad and its twin count as one.
uint64_t BaseAd(uint64_t aAd)
{
    static const auto table = [] {
        std::unordered_map<uint64_t, uint64_t> out;
        for (const auto& [from, to] : kAnimatedTwins)
        {
            out[RED4ext::TweakDBID(to).value] = RED4ext::TweakDBID(from).value;
        }
        for (const auto& [from, to] : kBrokenTwins)
        {
            out[RED4ext::TweakDBID(from).value] = RED4ext::TweakDBID(to).value;
        }
        return out;
    }();
    if (auto it = table.find(aAd); it != table.end())
    {
        return it->second;
    }
    const uint64_t still = AddedTwin(g_addedStills, aAd);
    return still ? still : aAd;
}

// A board's world position and size (the larger side of its mesh box; 2 m for a component ad, which has no box).
// False when the board cannot be read or a component's position is local to its entity.
bool BoardPlace(const void* aWrapper, float& aX, float& aY, float& aZ, float& aSize)
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const uintptr_t vtable = aWrapper ? Read<uintptr_t>(aWrapper, 0) : 0;
    const auto block = aWrapper ? Read<const uint32_t*>(aWrapper, kWrapperNodeRef) : nullptr;
    auto* target = aWrapper ? Read<uint8_t*>(aWrapper, kWrapperNode) : nullptr;
    if (!target || !block || *block == 0)
    {
        return false;
    }
    if (vtable == base + kNodeWrapperVtableRvaEarly)
    {
        aX = Read<float>(target, kNodePosition);
        aY = Read<float>(target, kNodePosition + 4);
        aZ = Read<float>(target, kNodePosition + 8);
        alignas(16) float box[8] = {};
        NodeMeshBox(target, box);
        aSize = static_cast<float>((std::max)({std::fabs(box[4] - box[0]), std::fabs(box[5] - box[1]),
                                               std::fabs(box[6] - box[2])}));
        if (!(aSize > 0.1f && aSize < 1000.0f))
        {
            aSize = 2.0f;
        }
        return true;
    }
    if (vtable == base + kComponentWrapperVtableRvaEarly && Read<uintptr_t>(target, 0) == base + kAdComponentVtableRvaKey)
    {
        // entIPlacedComponent::worldTransform (+0xE0, the same fixed-point WorldPosition as localTransform at +0xC0):
        // a component inside an entity has a local transform relative to the entity.
        constexpr size_t kComponentWorldTransform = 0xE0;
        int32_t fx = Read<int32_t>(target, kComponentWorldTransform), fy = Read<int32_t>(target, kComponentWorldTransform + 4),
                fz = Read<int32_t>(target, kComponentWorldTransform + 8);
        if (std::abs(fx) < 50 * 131072 && std::abs(fy) < 50 * 131072)
        {
            fx = Read<int32_t>(target, kComponentTransformKey);
            fy = Read<int32_t>(target, kComponentTransformKey + 4);
            fz = Read<int32_t>(target, kComponentTransformKey + 8);
        }
        if (std::abs(fx) < 50 * 131072 && std::abs(fy) < 50 * 131072)
        {
            return false;
        }
        aX = fx / 131072.0f;
        aY = fy / 131072.0f;
        aZ = fz / 131072.0f;
        aSize = 2.0f;
        return true;
    }
    return false;
}

// A board that now shows aAd: kept for the nearby rule until its sector unloads.
void NoteLiveBoard(const void* aWrapper, uint64_t aAd)
{
    LiveBoard board{};
    if (!BoardPlace(aWrapper, board.x, board.y, board.z, board.size))
    {
        return;
    }
    board.ad = BaseAd(aAd);
    std::lock_guard<std::mutex> lock(g_liveBoardMutex);
    g_liveBoards[aWrapper] = board;
}

// The board's shape as a bit: the format byte 4 bytes before its ad group, node and component alike. 0 when unreadable.
uint8_t* BoardGroupField(const void* aWrapper);
uint32_t BoardShapeBit(const void* aWrapper)
{
    const uint8_t* group = BoardGroupField(aWrapper);
    const uint8_t format = group ? group[-4] : 0xFF;
    return format < 32 ? 1u << format : 0;
}
// True when this session showed that the ad cannot be drawn on a board of this shape.
bool IsUnshowableAd(uint64_t aAd, uint32_t aShape)
{
    std::lock_guard<std::mutex> lock(g_trackedMutex);
    const auto it = g_unshowableShapes.find(aAd);
    return it != g_unshowableShapes.end() && (it->second & aShape) != 0;
}

// The distinct ads of an ad group and the groups it includes, an ad and its animated twin once, each as the first id
// the group lists for it, and those of kUnusedAds that belong in the group. Other mods change the lists while the game runs
// (Advert Controller), so a list is read again once it is a second old.
using AdList = std::shared_ptr<const std::vector<uint64_t>>;
AdList GroupAds(uint64_t aGroup)
{
    struct Entry
    {
        AdList ads;
        ULONGLONG readAt = 0;
    };
    constexpr ULONGLONG kKeepMs = 1000;
    static std::mutex mutex;
    static std::unordered_map<uint64_t, Entry> caches[2];
    const bool unused = g_unusedAds;
    auto& cache = caches[unused ? 1 : 0];
    std::lock_guard<std::mutex> lock(mutex);
    auto& entry = cache[aGroup];
    const ULONGLONG now = GetTickCount64();
    if (entry.ads && now - entry.readAt < kKeepMs)
    {
        return entry.ads;
    }
    std::vector<uint64_t> ads, listed;
    std::unordered_set<uint64_t> seen, groups;
    auto* db = RED4ext::TweakDB::Get();
    std::vector<uint64_t> pending{aGroup};
    while (db && !pending.empty())
    {
        const uint64_t group = pending.back();
        pending.pop_back();
        if (!groups.insert(group).second)
        {
            continue;
        }
        RED4ext::DynArray<RED4ext::TweakDBID> list;
        if (db->TryGetValue(RED4ext::TweakDBID(RED4ext::TweakDBID(group), ".advertisements"), list))
        {
            for (const auto& id : list)
            {
                NoteAddedTwin(id.value);
                listed.push_back(id.value);
            }
        }
        RED4ext::DynArray<RED4ext::TweakDBID> included;
        if (db->TryGetValue(RED4ext::TweakDBID(RED4ext::TweakDBID(group), ".includedGroups"), included))
        {
            for (const auto& id : included)
            {
                pending.push_back(id.value);
            }
        }
    }
    // Once every pair is known: a list may name the animated version first.
    for (const uint64_t id : listed)
    {
        if (seen.insert(BaseAd(id)).second)
        {
            ads.push_back(id);
        }
    }
    static const uint64_t cityWide = RED4ext::TweakDBID("Adverts.AllAdvertisements").value;
    if (unused && !ads.empty())
    {
        for (const auto& extra : kUnusedAds)
        {
            const bool here = aGroup == cityWide ||
                                std::any_of(extra.districts.begin(), extra.districts.end(), [aGroup](const char* aName) {
                                    return RED4ext::TweakDBID(aName).value == aGroup;
                                });
            const uint64_t id = RED4ext::TweakDBID(extra.name).value;
            if (here && db && db->GetRecord(RED4ext::TweakDBID(id)) && seen.insert(BaseAd(id)).second)
            {
                ads.push_back(id);
            }
        }
    }
    entry.readAt = now;
    if (!entry.ads || *entry.ads != ads)
    {
        if (entry.ads && g_diagnostics)
        {
            Log(Fmt("ad list %016llx changed: %zu ads, was %zu", static_cast<unsigned long long>(aGroup), ads.size(), entry.ads->size()));
        }
        entry.ads = std::make_shared<const std::vector<uint64_t>>(std::move(ads));
    }
    return entry.ads;
}

// True when the list has the ad, as itself or as its animated or still version.
bool InList(const std::vector<uint64_t>& aAds, uint64_t aAd)
{
    const uint64_t base = BaseAd(aAd);
    return std::any_of(aAds.begin(), aAds.end(), [base](uint64_t ad) { return BaseAd(ad) == base; });
}

// The district groups the district fix switches, and CDPR's two test groups. AllAdvertisements and special groups
// are not in it.
bool IsDistrictGroup(uint64_t aGroup)
{
    static const auto groups = [] {
        std::unordered_set<uint64_t> out;
        for (const auto& d : kAdDistricts)
        {
            if (d.group)
            {
                out.insert(RED4ext::TweakDBID(d.group).value);
            }
        }
        for (const char* name : {"Adverts.Spaceport", "Adverts.ExampleDitrictGroup", "Adverts.ExampleDitrictGroupWithInclude"})
        {
            out.insert(RED4ext::TweakDBID(name).value);
        }
        return out;
    }();
    return groups.count(aGroup) != 0;
}

// How close two boards showing the same ad may be, by the larger board's size (the longest side of its mesh box):
// 20 m for a 2 m poster, 45 m for a 12 m board, 75 m for a 24 m billboard, at most 250 m.
float NearbyRadius(float aSize, float aOtherSize)
{
    return (std::min)(15.0f + 2.5f * (std::max)(aSize, aOtherSize), 250.0f);
}

// The board's own ad group field: world::AdvertisementNode +0x70 (reached through the node instance's THandle at
// +0x60) or AdvertisementWidgetComponent +0x2B4. The game reads it for the ad list (wrapper GetAdGroupTDBID), the
// district fallback picture and SetLightTintByAdGroup (the tint), so a switch written here reaches all three. The
// field is reloaded with the sector.
constexpr size_t kAdNodeGroup = 0x70;
constexpr size_t kAdComponentGroup = 0x2B4;
const build::Address kAdNodeTypeRva{0x3BC38A8, 0x4fc9988}; // the world::AdvertisementNode type pointer
uint8_t* BoardGroupField(const void* aWrapper)
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const uintptr_t vtable = aWrapper ? Read<uintptr_t>(aWrapper, 0) : 0;
    const auto block = aWrapper ? Read<const uint32_t*>(aWrapper, kWrapperNodeRef) : nullptr;
    auto* target = aWrapper ? Read<uint8_t*>(aWrapper, kWrapperNode) : nullptr;
    if (!target || !block || *block == 0)
    {
        return nullptr;
    }
    if (vtable == base + kNodeWrapperVtableRvaEarly)
    {
        auto* node = Read<uint8_t*>(target, kNodeInstanceNodeHandle);
        const auto* nodeRef = Read<const uint32_t*>(target, kNodeInstanceNodeHandle + 8);
        if (!node || !nodeRef || *nodeRef == 0)
        {
            return nullptr;
        }
        // The check the game's own cast makes (0x1403105fc): the node's native type (vfunc +0x8) is
        // world::AdvertisementNode, whose type pointer the exe keeps at 0x143BC38A8.
        using GetTypeFn = const void* (*)(const void*);
        const auto getType = reinterpret_cast<GetTypeFn>(Read<const uintptr_t*>(node, 0)[1]);
        const void* adNodeType = *reinterpret_cast<const void* const*>(base + kAdNodeTypeRva);
        return adNodeType && getType(node) == adNodeType ? node + kAdNodeGroup : nullptr;
    }
    if (vtable == base + kComponentWrapperVtableRvaEarly && Read<uintptr_t>(target, 0) == base + kAdComponentVtableRvaKey)
    {
        return target + kAdComponentGroup;
    }
    return nullptr;
}

// DistrictGroups: once per board, a board on a district group takes the group of the district it stands in.
void ApplyDistrictGroup(const void* aWrapper)
{
    if (!g_districtGroups || !aWrapper)
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_districtMutex);
        if (!g_districtDone.insert(aWrapper).second)
        {
            return;
        }
    }
    uint8_t* field = BoardGroupField(aWrapper);
    if (!field)
    {
        return;
    }
    uint64_t group = 0;
    std::memcpy(&group, field, sizeof(group));
    float x, y, z, size;
    if (!IsDistrictGroup(group) || !BoardPlace(aWrapper, x, y, z, size))
    {
        return;
    }
    const uint64_t district = DistrictGroupAt(x, y);
    if (district && district != group)
    {
        std::memcpy(field, &district, sizeof(district));
        ++g_districtSwitched;
    }
}

// AdvertisementWidgetNodeInstanceWrapper / AdvertisementWidgetComponentWrapper::GetAdGroupTDBID (wrapper slot +0x138).
constexpr Target kNodeGetGroup{"AdvertisementWidgetNodeInstanceWrapper::GetAdGroupTDBID", 0x30fa34,
                               {0x40, 0x53, 0x48, 0x83, 0xec, 0x40, 0x48, 0x8b, 0x41, 0x18, 0x0f, 0x57, 0xc0, 0x48, 0x8b,
                                0xda}};
constexpr Target kComponentGetGroup{"AdvertisementWidgetComponentWrapper::GetAdGroupTDBID", 0x8130a8,
                                    {0x40, 0x53, 0x48, 0x83, 0xec, 0x30, 0x48, 0x8b, 0x41, 0x18, 0x0f, 0x57, 0xc0, 0x48,
                                     0x8b, 0xda}};
using GetGroupFn = uint64_t* (*)(void*, uint64_t*);
GetGroupFn g_nodeGetGroupOriginal = nullptr;
GetGroupFn g_componentGetGroupOriginal = nullptr;
uint64_t* NodeGetGroupDetour(void* aWrapper, uint64_t* aOut)
{
    ApplyDistrictGroup(aWrapper);
    return Orig(g_nodeGetGroupOriginal, aWrapper, aOut);
}
uint64_t* ComponentGetGroupDetour(void* aWrapper, uint64_t* aOut)
{
    ApplyDistrictGroup(aWrapper);
    return Orig(g_componentGetGroupOriginal, aWrapper, aOut);
}

// AdvertisementsLayer::AcquireRandomAdForComponent: picks a new ad for a board that has none (a pinned board never
// gets here). Replaced while AdVariety is on; the group it reads has DistrictGroups applied (GetAdGroupTDBID).
constexpr Target kAcquireAd{"AdvertisementsLayer::AcquireRandomAdForComponent", 0x187e14,
                            {0x48, 0x89, 0x5c, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x55, 0x57, 0x41, 0x54, 0x41,
                             0x56}};
using AcquireAdFn = void (*)(void*, void*);
AcquireAdFn g_acquireAdOriginal = nullptr;
// Wrapper vtable slots the game's pick calls: +0x138 the board's ad group, +0xE0 TrySetRandomContentFromTweak (the
// plugin's SetAd hooks), +0xC0 RefreshFluffData after an ad is set.
constexpr size_t kWrapperGetGroupSlot = 0x138;
constexpr size_t kWrapperSetAdSlot = 0xE0;
constexpr size_t kWrapperRefreshSlot = 0xC0;

void AcquireAdDetour(void* aLayer, void* aWrapperPtr)
{
    Cost cost(kCostAdPick);
    void* wrapper = aWrapperPtr ? *reinterpret_cast<void**>(aWrapperPtr) : nullptr;
    if (!wrapper || !g_adVariety)
    {
        return Orig(g_acquireAdOriginal, aLayer, aWrapperPtr);
    }
    const auto* vtable = Read<const uintptr_t*>(wrapper, 0);
    uint64_t group = 0;
    reinterpret_cast<uint64_t* (*)(void*, uint64_t*)>(vtable[kWrapperGetGroupSlot / 8])(wrapper, &group);
    LiveBoard self{};
    const bool placed = BoardPlace(wrapper, self.x, self.y, self.z, self.size);
    const AdList list = GroupAds(group);
    const auto& ads = *list;
    if (ads.empty())
    {
        ++g_varietyToGame;
        return Orig(g_acquireAdOriginal, aLayer, aWrapperPtr);
    }
    // distance: to the closest board showing the ad. room: how far past the nearby radius the tightest such board stands
    // (negative: too close).
    struct Candidate
    {
        float distance, room;
        uint64_t ad;
    };
    std::vector<Candidate> order;
    order.reserve(ads.size());
    {
        std::lock_guard<std::mutex> lock(g_liveBoardMutex);
        for (uint64_t ad : ads)
        {
            float distance = FLT_MAX, room = FLT_MAX;
            if (g_adVariety && placed)
            {
                const uint64_t baseAd = BaseAd(ad);
                for (const auto& [other, board] : g_liveBoards)
                {
                    if (board.ad != baseAd || other == wrapper)
                    {
                        continue;
                    }
                    const float dx = board.x - self.x, dy = board.y - self.y, dz = board.z - self.z;
                    const float apart = std::sqrt(dx * dx + dy * dy + dz * dz);
                    distance = (std::min)(distance, apart);
                    room = (std::min)(room, apart - NearbyRadius(self.size, board.size));
                }
            }
            order.push_back({distance, room, ad});
        }
    }
    static thread_local std::mt19937 random{std::random_device{}()};
    std::shuffle(order.begin(), order.end(), random);
    // Free ads first, the one whose closest copy is farthest away first, ads shown nowhere in random order. Then the rest
    // by room, which lets a large board's copies count from farther away.
    std::stable_sort(order.begin(), order.end(), [](const Candidate& a, const Candidate& b) {
        const bool freeA = a.room >= 0, freeB = b.room >= 0;
        return freeA != freeB ? freeA : freeA ? a.distance > b.distance : a.room > b.room;
    });
    const bool anyFree = order.front().room >= 0;
    const auto setAd = reinterpret_cast<bool (*)(void*, const uint64_t*)>(vtable[kWrapperSetAdSlot / 8]);
    for (const auto& [distance, room, ad] : order)
    {
        if (setAd(wrapper, &ad))
        {
            reinterpret_cast<void (*)(void*)>(vtable[kWrapperRefreshSlot / 8])(wrapper);
            ++g_varietyPicks;
            for (const auto& extra : kUnusedAds)
            {
                g_varietyUnused += ad == RED4ext::TweakDBID(extra.name).value ? 1 : 0;
            }
            if (anyFree && order.back().room < 0)
            {
                ++g_varietyAvoided;
            }
            if (!anyFree)
            {
                ++g_varietyAllNearby;
            }
            return;
        }
    }
    ++g_varietyToGame;
    Orig(g_acquireAdOriginal, aLayer, aWrapperPtr);
}

bool SetAdWith(void* aWrapper, const uint64_t* aAd, uint64_t aPlace, SetAdFn aOriginal)
{
    if (!aAd)
    {
        return Orig(aOriginal, aWrapper, aAd);
    }
    if (g_testPattern)
    {
        // A board whose shape the pattern lacks stays on its own ad. The pattern is not remembered for the place.
        const uint64_t pattern = PatternFor(aPlace);
        if (Orig(aOriginal, aWrapper, &pattern))
        {
            ++g_adPicks;
            ++g_patternBoards;
            std::lock_guard<std::mutex> lock(g_trackedMutex);
            if (auto it = g_tracked.find(aWrapper); it != g_tracked.end())
            {
                it->second.ad = pattern;
            }
            return true;
        }
        ++g_patternRefused;
        if (static std::atomic<uint32_t> seen{0}; g_diagnostics)
        {
            const uint32_t bit = BoardShapeBit(aWrapper);
            if (!(seen.fetch_or(bit) & bit))
            {
                Log(Fmt("test pattern: a board of shape bit %08x refused it", bit));
            }
        }
    }
    const bool recover = g_recoverStuckAds;
    const uint32_t shape = recover ? BoardShapeBit(aWrapper) : 0;
    // The game's pick, or its replacement. The game's own call refuses an ad with no layout for the board's shape
    // and leaves the board as it was, so a refused replacement falls back to the game's pick.
    bool animated = false;
    uint64_t replacement = AdReplacement(*aAd, animated);
    if (recover && replacement && IsUnshowableAd(replacement, shape))
    {
        replacement = 0;
    }
    if (recover && !replacement && IsUnshowableAd(*aAd, shape))
    {
        return false;
    }
    uint64_t chosen = replacement ? replacement : *aAd;
    const uint64_t place = aPlace;
    uint64_t remembered = 0;
    if (g_sameAdOnReturn && place)
    {
        std::lock_guard<std::mutex> lock(g_slotMutex);
        auto it = g_adByPlace.find(place);
        remembered = it != g_adByPlace.end() ? it->second : 0;
    }
    if (remembered)
    {
        bool rememberedAnimated = false;
        if (const uint64_t r = AdReplacement(remembered, rememberedAnimated))
        {
            remembered = r;
        }
        if (recover && IsUnshowableAd(remembered, shape))
        {
            remembered = 0;
        }
        // An ad its board's list no longer has, such as one switched off in another mod's menu, does not come back.
        uint64_t group = 0;
        const auto* vtable = Read<const uintptr_t*>(aWrapper, 0);
        reinterpret_cast<uint64_t* (*)(void*, uint64_t*)>(vtable[kWrapperGetGroupSlot / 8])(aWrapper, &group);
        const AdList list = GroupAds(group);
        if (remembered && !list->empty() && !InList(*list, remembered))
        {
            remembered = 0;
            ++g_adUnlisted;
        }
    }
    uint64_t shown = chosen;
    bool ok = false;
    if (remembered && remembered != chosen && Orig(aOriginal, aWrapper, &remembered))
    {
        ok = true;
        shown = remembered;
        ++g_adKept;
    }
    else
    {
        ok = Orig(aOriginal, aWrapper, &chosen);
        if (ok && replacement)
        {
            ++(animated ? g_adAnimated : g_adBrokenTwin);
        }
        else if (!ok && replacement && !(recover && IsUnshowableAd(*aAd, shape)))
        {
            ++g_adAnimatedRefused;
            shown = *aAd;
            ok = Orig(aOriginal, aWrapper, aAd);
        }
    }
    if (!ok)
    {
        return ok;
    }
    ++g_adPicks;
    {
        std::lock_guard<std::mutex> lock(g_trackedMutex);
        if (auto it = g_tracked.find(aWrapper); it != g_tracked.end())
        {
            it->second.ad = shown;
        }
    }
    if (g_diagnostics)
    {
        NoteBoard(aWrapper);
    }
    if (g_adVariety || g_diagnostics)
    {
        NoteLiveBoard(aWrapper, shown);
    }
    std::lock_guard<std::mutex> lock(g_slotMutex);
    if (place)
    {
        g_adByPlace[place] = shown;
    }
    if (!g_diagnostics)
    {
        return ok;
    }
    auto [it, fresh] = g_slotAds.try_emplace(aWrapper);
    if (!fresh)
    {
        if (it->second.ad == shown)
        {
            ++g_adRepickSame;
        }
        else if (it->second.fallbackSince)
        {
            ++g_adRepickRespawn;
        }
        else
        {
            ++g_adRepickLive;
            if (g_adPickLines.fetch_add(1) < 20)
            {
                Log(Fmt("ad changed while live: slot %p, ad %016llx -> %016llx", aWrapper,
                        static_cast<unsigned long long>(it->second.ad), static_cast<unsigned long long>(shown)));
            }
        }
    }
    it->second.ad = shown;
    NoteWatchedAd(aWrapper, shown, shown != *aAd);
    it->second.fallbackSince = false;
    return ok;
}

// A board placed with a fixed ad (enableOverride and adOverrideTDBID) takes it from its node or component as that loads, without a
// pick. With TestPattern on the field holds the pattern's ad for the length of the call.
constexpr Target kSpecificAd{"AdvertisementNode::AcquireSpecificAdvertisementFromTweak", 0x188a0c,
                             {0x48, 0x89, 0x5c, 0x24, 0x08, 0x55, 0x48, 0x8b, 0xec, 0x48, 0x83, 0xec, 0x60, 0x48, 0x8b,
                              0x91}};
constexpr Target kSpecificComponentAd{"AdvertisementWidgetComponent::AcquireSpecificAdvertisementFromTweak", 0x1888f0,
                                      {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x7c, 0x24, 0x18, 0x55, 0x48, 0x8b,
                                       0xec, 0x48, 0x83}};
constexpr size_t kNodeFixedAd = 0x84;
constexpr size_t kComponentFixedAd = 0x2C8;
using SpecificAdFn = void (*)(uint8_t*);
SpecificAdFn g_specificAdOriginal = nullptr;
SpecificAdFn g_specificComponentAdOriginal = nullptr;

void SpecificAdWith(uint8_t* aOwner, size_t aField, SpecificAdFn aOriginal)
{
    uint64_t fixed = 0;
    std::memcpy(&fixed, aOwner + aField, sizeof(fixed));
    // Two fixed ads are ids the game has no ad for. RecoverStuckAds gives those boards the ad of that brand it does have.
    static const std::unordered_map<uint64_t, uint64_t> misnamed{
        {RED4ext::TweakDBID("Adverts.Kiroshi").value, RED4ext::TweakDBID("Adverts.kiroshi").value},
        {RED4ext::TweakDBID("Adverts.All_Foods").value, RED4ext::TweakDBID("Adverts.All_Foods_2").value}};
    const auto real = g_recoverStuckAds ? misnamed.find(fixed) : misnamed.end();
    const uint64_t shown = !fixed ? 0 : g_testPattern ? PatternFor(fixed) : real != misnamed.end() ? real->second : 0;
    if (!shown)
    {
        return aOriginal(aOwner);
    }
    std::memcpy(aOwner + aField, &shown, sizeof(shown));
    aOriginal(aOwner);
    std::memcpy(aOwner + aField, &fixed, sizeof(fixed));
    ++(g_testPattern ? g_patternFixed : g_misnamedFixed);
}

void SpecificAdDetour(uint8_t* aNode)
{
    SpecificAdWith(aNode, kNodeFixedAd, g_specificAdOriginal);
}

void SpecificComponentAdDetour(uint8_t* aComponent)
{
    SpecificAdWith(aComponent, kComponentFixedAd, g_specificComponentAdOriginal);
}

bool SetAdDetour(void* aWrapper, const uint64_t* aAd)
{
    Cost cost(kCostSetAd);
    return SetAdWith(aWrapper, aAd, aAd ? PlaceKey(aWrapper) : 0, g_setAdOriginal);
}

// AdvertisementWidgetComponentWrapper::TrySetRandomContentFromTweak: the same for an ad component in an entity.
SetAdFn g_setComponentAdOriginal = nullptr;

bool SetComponentAdDetour(void* aWrapper, const uint64_t* aAd)
{
    Cost cost(kCostSetComponentAd);
    const uint64_t place = aAd ? ComponentPlaceKey(aWrapper) : 0;
    if (place)
    {
        ++g_componentPicks;
    }
    return SetAdWith(aWrapper, aAd, place, g_setComponentAdOriginal);
}

// WorldFluffLayer::RegisterWorldFluffComponent(const SharedStorage<wrapper>&): puts a board on the waiting list (+0x188,
// guarded by the byte spin lock at +0x180). A board whose ad override is on (RequiresResourcePath) and whose layout path
// (wrapper +0x20) is empty only gets the district image.
constexpr Target kRegister{"WorldFluffLayer::RegisterWorldFluffComponent", 0x5d0510,
                           {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x20, 0x56, 0x57, 0x41, 0x54, 0x41,
                            0x56}};
// WorldFluffLayer vtable +0x210: the ad's file has no item for the board's layout name. Every board of the instance gets the district image and is
// unregistered.
constexpr Target kLoadFailed{"WorldFluffLayer: no layout", 0x276afd0,
                             {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x30,
                              0x48}};
// ~SharedStorage<wrapper>(pair*): drops one strong reference.
const build::Address kReleaseWrapperRva{0x30ec48, 0x0};
constexpr size_t kLayerPendingLock = 0x180;
constexpr size_t kLayerPending = 0x188;
constexpr size_t kLayerPendingCount = 0x194;
constexpr size_t kWrapperPath = 0x20;
constexpr size_t kWrapperItem = 0x28; // the layout in that file, compared with the path by FindCompatibleInstance
constexpr size_t kGroupToEnableOverride = 0x10; // enableOverride after adGroupTDBID, node and component alike
constexpr size_t kGroupToOverrideAd = 0x14;     // adOverrideTDBID, the node's
constexpr ULONGLONG kSweepMs = 500;
constexpr uint32_t kSweepMisses = 3; // a board must be missing this many sweeps in a row
constexpr uint32_t kRecoverTries = 4;
struct WrapperHandle
{
    void* wrapper;
    uint32_t* block;
};
using RegisterFn = void (*)(void*, const WrapperHandle*);
RegisterFn g_registerOriginal = nullptr;
using LoadFailedFn = void (*)(void*, void*);
LoadFailedFn g_loadFailedOriginal = nullptr;
thread_local bool t_loadFailed = false;

void ReleaseWrapper(WrapperHandle aHandle)
{
    if (!kReleaseWrapperRva.Exists())
    {
        // 2.51 has no function for it. Its own code: drop the count, and on the last one destroy the wrapper and give its memory back.
        constexpr uintptr_t kInternalReleaseRva = 0x2a20e0; // red::internal::AtomicSharedStorage::InternalRelease -> whether it was the last
        const auto exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        if (!reinterpret_cast<bool (*)(WrapperHandle*)>(exe + kInternalReleaseRva)(&aHandle) || !aHandle.wrapper)
        {
            return;
        }
        const auto* vtable = *static_cast<const uintptr_t* const*>(aHandle.wrapper);
        void* allocator = reinterpret_cast<void* (*)(void*)>(vtable[2])(aHandle.wrapper);
        reinterpret_cast<void (*)(void*, uint32_t)>(vtable[3])(aHandle.wrapper, 0);
        struct
        {
            void* memory;
            uint64_t size;
        } block{aHandle.wrapper, 0};
        reinterpret_cast<void (*)(void*, void*)>((*static_cast<const uintptr_t* const*>(allocator))[4])(allocator, &block);
        return;
    }
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    reinterpret_cast<void (*)(WrapperHandle*)>(base + kReleaseWrapperRva)(&aHandle);
}

// Turns the board's ad override off in its loaded node or component, so it is given an ad from its group like any other
// board. The field is reloaded with the sector. False when the override is off or the board cannot be read.
bool ClearAdOverride(const void* aWrapper)
{
    uint8_t* group = BoardGroupField(aWrapper);
    if (!group || group[kGroupToEnableOverride] != 1)
    {
        return false;
    }
    group[kGroupToEnableOverride] = 0;
    return true;
}

void LogRecovery(const void* aWrapper, const char* aWhy, uint64_t aAd)
{
    if (!g_diagnostics || g_recoverLines.fetch_add(1) >= 200)
    {
        return;
    }
    float x = 0, y = 0, z = 0, size = 0;
    BoardPlace(aWrapper, x, y, z, size);
    uint64_t group = 0;
    if (const uint8_t* field = BoardGroupField(aWrapper))
    {
        std::memcpy(&group, field, sizeof(group));
    }
    Log(Fmt("stuck ad: board (%.1f, %.1f, %.1f), %s; group %016llx, ad %s (%016llx), layout %016llx", x, y, z, aWhy,
            static_cast<unsigned long long>(group), aAd ? AdName(aAd).c_str() : "none",
            static_cast<unsigned long long>(aAd), static_cast<unsigned long long>(Read<uint64_t>(aWrapper, kWrapperPath))));
}

// True when a district's list, the city-wide list or the board's own has the ad, as itself or as its animated twin.
bool IsListedAd(uint64_t aAd, uint64_t aGroup)
{
    static const auto listed = [] {
        std::unordered_set<uint64_t> out;
        std::vector<const char*> groups{"Adverts.AllAdvertisements", "Adverts.Spaceport"};
        for (const auto& d : kAdDistricts)
        {
            if (d.group)
            {
                groups.push_back(d.group);
            }
        }
        for (const char* group : groups)
        {
            const AdList ads = GroupAds(RED4ext::TweakDBID(group).value);
            for (const uint64_t ad : *ads)
            {
                out.insert(BaseAd(ad));
            }
        }
        return out;
    }();
    if (listed.count(BaseAd(aAd)))
    {
        return true;
    }
    return InList(*GroupAds(aGroup), aAd);
}

// OverrideSetAds 1 leaves boards set to one of these: a venue, a district, or a company with a building, shop or neon of its own near boards
// set to its ad. The ad stays in the ad lists.
constexpr const char* kKeptSetAds[] = {
    "Adverts.lizzies",       "Adverts.gomorrah",      "Adverts.konpeki",         "Adverts.Pacifica_Hotels", "Adverts.Pacifica",
    "Adverts.spaceport",     "Adverts.northoak",      "Adverts.crystal_palace",  "Adverts.Arasaka",         "Adverts.arasaka_soldier",
    "Adverts.relic_arasaka", "Adverts.Militech",      "Adverts.Ncpd",            "Adverts.nightcorp",       "Adverts.Dynalar",
    "Adverts.kiroshi",       "Adverts.Avante",        "Adverts.Giovanni_Brizzi", "Adverts.Caliente",        "Adverts.fuyutsuki_boombox",
    "Adverts.Jinguji",       "Adverts.jinguji_street"};
bool IsKeptSetAd(uint64_t aAd)
{
    static const auto kept = [] {
        std::unordered_set<uint64_t> out;
        for (const char* name : kKeptSetAds)
        {
            for (const char* twin : {"", "_Animated", "_animated"})
            {
                out.insert(RED4ext::TweakDBID((std::string(name) + twin).c_str()).value);
            }
        }
        return out;
    }();
    return kept.count(aAd) != 0;
}

// OverrideSetAds: a board node set to one ad holds it as it loads. The board's copy is cleared so the layer picks from its list, and
// enableOverride goes off, or the layer would not queue a board without an ad. The definition is shared, so later copies of the board
// arrive with it off and DropInheritedAd clears theirs. A board with no list to pick from keeps its ad. Ad components, such as vending
// machine screens, keep theirs.
void DropSetAd(void* aWrapper)
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if ((!g_overrideSetAds && !g_diagnostics) || Read<uintptr_t>(aWrapper, 0) != base + kNodeWrapperVtableRvaEarly ||
        Read<uint64_t>(aWrapper, kWrapperPath) == 0)
    {
        return;
    }
    const uint8_t* field = BoardGroupField(aWrapper);
    if (!field || field[kGroupToEnableOverride] != 1)
    {
        return;
    }
    const uint64_t group = Read<uint64_t>(field, 0);
    const uint64_t ad = Read<uint64_t>(field, kGroupToOverrideAd);
    const bool listed = IsListedAd(ad, group);
    const bool kept = listed && IsKeptSetAd(ad);
    const bool replace = (g_overrideSetAds == 2 || (g_overrideSetAds == 1 && listed && !kept)) && !GroupAds(group)->empty();
    ++g_setAds;
    g_setAdsListed += listed ? 1 : 0;
    g_setAdsKept += kept ? 1 : 0;
    g_setAdsReplaced += replace ? 1 : 0;
    const auto* node = Read<const uint8_t*>(aWrapper, kWrapperNode);
    if (g_diagnostics && node && IsWatched(node))
    {
        Log(Fmt("watch: slot %p at (%.1f, %.1f, %.1f) is set to ad %016llx, %s; %s", aWrapper, Read<float>(node, kNodePosition),
                Read<float>(node, kNodePosition + 4), Read<float>(node, kNodePosition + 8), static_cast<unsigned long long>(ad),
                kept ? "which is of a venue, district or company" : listed ? "which is in an ad list" : "which is in no ad list", replace ? "it picks its own" : "it keeps it"));
    }
    if (replace)
    {
        ClearAdOverride(aWrapper);
        std::memset(static_cast<uint8_t*>(aWrapper) + kWrapperPath, 0, sizeof(uint64_t));
        std::memset(static_cast<uint8_t*>(aWrapper) + kWrapperItem, 0, sizeof(uint64_t));
    }
}

// A new board node set to no ad of its own that already holds one took it from its shared definition: another copy picked it. The board's
// copy is cleared, so the layer picks for it. The definition is left alone, and a component ad has a definition of its own.
void DropInheritedAd(void* aWrapper)
{
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (Read<uintptr_t>(aWrapper, 0) != base + kNodeWrapperVtableRvaEarly)
    {
        return;
    }
    const uint64_t path = Read<uint64_t>(aWrapper, kWrapperPath);
    const auto* node = Read<const uint8_t*>(aWrapper, kWrapperNode);
    if (g_diagnostics && node && IsWatched(node))
    {
        Log(Fmt("watch: slot %p at (%.1f, %.1f, %.1f) loaded, already holding ad file 0x%llx", aWrapper, Read<float>(node, kNodePosition),
                Read<float>(node, kNodePosition + 4), Read<float>(node, kNodePosition + 8), static_cast<unsigned long long>(path)));
    }
    if (path == 0)
    {
        return;
    }
    const uint8_t* group = BoardGroupField(aWrapper);
    if (!group || group[kGroupToEnableOverride] != 0)
    {
        return;
    }
    ++g_inheritedAds;
    if (g_ownAdPerBoard || (g_overrideSetAds && Read<uint64_t>(group, kGroupToOverrideAd) != 0))
    {
        std::memset(static_cast<uint8_t*>(aWrapper) + kWrapperPath, 0, sizeof(uint64_t));
        std::memset(static_cast<uint8_t*>(aWrapper) + kWrapperItem, 0, sizeof(uint64_t));
        ++g_inheritedCleared;
    }
}

void RegisterDetour(void* aLayer, const WrapperHandle* aHandle)
{
    void* wrapper = aHandle ? aHandle->wrapper : nullptr;
    if (wrapper && aHandle->block && IsAdLayer(aLayer))
    {
        {
            std::lock_guard<std::mutex> lock(g_trackedMutex);
            auto [it, fresh] = g_tracked.try_emplace(wrapper);
            if (fresh)
            {
                _InterlockedIncrement(reinterpret_cast<volatile long*>(aHandle->block));
                it->second.block = aHandle->block;
            }
        }
        if (g_recoverStuckAds && Read<uint64_t>(wrapper, kWrapperPath) == 0 && ClearAdOverride(wrapper))
        {
            ++g_recoverEmpty;
            LogRecovery(wrapper, "its ad override is empty, so it takes an ad of its group", 0);
        }
        DropSetAd(wrapper);
        DropInheritedAd(wrapper);
    }
    Orig(g_registerOriginal, aLayer, aHandle);
}

void LoadFailedDetour(void* aLayer, void* aInstance)
{
    if (g_recoverStuckAds && IsAdLayer(aLayer) && aInstance)
    {
        const void* instance = Read<const void*>(aInstance, 0);
        const auto* list = instance ? Read<const WrapperHandle*>(instance, kInstanceWrappers) : nullptr;
        const uint32_t count = list ? Read<uint32_t>(instance, kInstanceWrapperCount) : 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            uint64_t ad = 0;
            const uint32_t shape = BoardShapeBit(list[i].wrapper);
            {
                std::lock_guard<std::mutex> lock(g_trackedMutex);
                auto it = g_tracked.find(list[i].wrapper);
                if (it == g_tracked.end())
                {
                    continue;
                }
                it->second.loadFailed = true;
                ad = it->second.ad;
                if (ad)
                {
                    g_unshowableShapes[ad] |= shape;
                }
            }
            LogRecovery(list[i].wrapper, "its ad has no layout for this shape", ad);
        }
    }
    if (build::Is251() && aInstance) // the boards leave the layer in here, not through the unregister hook
    {
        const void* instance = Read<const void*>(aInstance, 0);
        const auto* list = instance ? Read<const WrapperHandle*>(instance, kInstanceWrappers) : nullptr;
        for (uint32_t i = 0, count = list ? Read<uint32_t>(instance, kInstanceWrapperCount) : 0; i < count; ++i)
        {
            NoteGone(list[i].wrapper);
        }
    }
    t_loadFailed = g_recoverStuckAds;
    Orig(g_loadFailedOriginal, aLayer, aInstance);
    t_loadFailed = false;
}

// A board that is neither waiting nor on a live ad for kSweepMisses sweeps has been dropped by the game: it is queued
// again for another ad, its override off. With no ad of its own group to show it takes its district's group from the
// third try on. Runs on the layer's thread, after its tick.
void SweepStuckBoards(void* aLayer)
{
    static ULONGLONG next = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < next)
    {
        return;
    }
    next = now + kSweepMs;
    static std::unordered_set<const void*> placed;
    static std::unordered_set<const void*> live;
    placed.clear();
    live.clear();
    {
        auto* spin = reinterpret_cast<volatile char*>(static_cast<uint8_t*>(aLayer) + kLayerPendingLock);
        while (_InterlockedCompareExchange8(spin, static_cast<char>(0xFF), 0) != 0)
        {
            YieldProcessor();
        }
        const auto* list = Read<const WrapperHandle*>(aLayer, kLayerPending);
        const uint32_t count = Read<uint32_t>(aLayer, kLayerPendingCount);
        for (uint32_t i = 0; list && i < count; ++i)
        {
            placed.insert(list[i].wrapper);
        }
        _InterlockedExchange8(spin, 0);
    }
    const auto* instances = Read<const WrapperHandle*>(aLayer, kLayerInstances);
    const uint32_t instanceCount = Read<uint32_t>(aLayer, kLayerInstanceCount);
    for (uint32_t i = 0; instances && i < instanceCount; ++i)
    {
        const void* instance = instances[i].wrapper;
        const auto* list = instance ? Read<const WrapperHandle*>(instance, kInstanceWrappers) : nullptr;
        const uint32_t count = list ? Read<uint32_t>(instance, kInstanceWrapperCount) : 0;
        for (uint32_t k = 0; k < count; ++k)
        {
            live.insert(list[k].wrapper);
        }
    }
    struct Requeue
    {
        WrapperHandle handle;
        uint64_t ad;
        uint32_t tries;
        bool loadFailed;
    };
    std::vector<Requeue> requeue;
    {
        std::lock_guard<std::mutex> lock(g_trackedMutex);
        for (auto& [wrapper, board] : g_tracked)
        {
            if (live.count(wrapper) != 0)
            {
                if (board.tries && board.tries <= kRecoverTries && !board.loadFailed)
                {
                    ++g_recoverLive;
                    board.tries = 0;
                }
                board.misses = 0;
                continue;
            }
            if (placed.count(wrapper) != 0)
            {
                board.misses = 0;
                continue;
            }
            if (board.tries > kRecoverTries || ++board.misses < kSweepMisses)
            {
                continue;
            }
            board.misses = 0;
            if (++board.tries > kRecoverTries)
            {
                ++g_recoverGaveUp;
                continue;
            }
            _InterlockedIncrement(reinterpret_cast<volatile long*>(board.block));
            requeue.push_back({{wrapper, board.block}, board.ad, board.tries, board.loadFailed});
            board.loadFailed = false;
        }
    }
    for (const Requeue& r : requeue)
    {
        const auto* target = Read<const uint32_t*>(r.handle.wrapper, kWrapperNodeRef);
        if (target && *target != 0)
        {
            const bool noAd = Read<uint64_t>(r.handle.wrapper, kWrapperPath) == 0;
            if (!r.loadFailed && !noAd && r.ad)
            {
                const uint32_t shape = BoardShapeBit(r.handle.wrapper);
                std::lock_guard<std::mutex> lock(g_trackedMutex);
                g_unshowableShapes[r.ad] |= shape;
            }
            ++(r.loadFailed ? g_recoverLoad : noAd ? g_recoverNoAd : g_recoverLost);
            ClearAdOverride(r.handle.wrapper);
            if (noAd && r.tries >= 3)
            {
                float x, y, z, size;
                uint8_t* group = BoardGroupField(r.handle.wrapper);
                const uint64_t district =
                    group && BoardPlace(r.handle.wrapper, x, y, z, size) ? DistrictGroupAt(x, y) : 0;
                if (district)
                {
                    std::memcpy(group, &district, sizeof(district));
                }
            }
            LogRecovery(r.handle.wrapper,
                        r.loadFailed ? "queued again, its ad has no layout for this shape"
                        : noAd       ? "queued again, no ad could be picked for it"
                                     : "queued again, its ad's file did not load",
                        r.ad);
            Orig(g_registerOriginal, aLayer, &r.handle);
        }
        ReleaseWrapper(r.handle);
    }
}

// The layer goes away with the world: its boards are let go.
void ForgetTrackedBoards()
{
    std::vector<WrapperHandle> held;
    {
        std::lock_guard<std::mutex> lock(g_trackedMutex);
        for (const auto& [wrapper, board] : g_tracked)
        {
            held.push_back({wrapper, board.block});
        }
        g_tracked.clear();
    }
    for (const WrapperHandle& handle : held)
    {
        ReleaseWrapper(handle);
    }
}

// The numbers AdSystemOverhaul_LiveStats hands out, as "name=value;" pairs, renewed with each quality sample. Empty
// while Diagnostics is off.
std::mutex g_liveStatsMutex;
std::string g_liveStats;       // under g_liveStatsMutex
ULONGLONG g_liveStatsAt = 0;   // under g_liveStatsMutex

// Where texture space ran low: the camera's place each time the free share of the page drops below a mark, once until it
// has been kTightClear points above it again, and the lowest of the session.
constexpr double kTightMarks[] = {10.0, 5.0}; // percent of the page free; from the first, out-of-view ads give textures up
constexpr double kTightClear = 5.0;
std::string g_lowestSpace; // under g_liveStatsMutex: the session's lowest, for the summary

std::string LowestSpace()
{
    std::lock_guard<std::mutex> lock(g_liveStatsMutex);
    return g_lowestSpace;
}

void NoteFreeSpace(double aPercent, uint32_t aLive, uint32_t aInView, uint32_t aFreeSlots)
{
    static bool below[std::size(kTightMarks)] = {};
    static double lowest = 100.0;
    if (g_cullScale.load() <= 0)
    {
        return; // no camera position yet
    }
    const std::string where = Fmt("%.1f%% of the texture page free at camera (%.1f, %.1f, %.1f), %u live ads, %u in view, %u "
                                  "texture entries free",
                                  aPercent, static_cast<float>(g_camPos[0]), static_cast<float>(g_camPos[1]),
                                  static_cast<float>(g_camPos[2]), aLive, aInView, aFreeSlots);
    for (size_t i = 0; i < std::size(kTightMarks); ++i)
    {
        if (!below[i] && aPercent < kTightMarks[i])
        {
            below[i] = true;
            Log(Fmt("texture space low, under %.0f%%: ", kTightMarks[i]) + where);
        }
        else if (below[i] && aPercent >= kTightMarks[i] + kTightClear)
        {
            below[i] = false;
        }
    }
    if (aPercent < lowest)
    {
        lowest = aPercent;
        std::lock_guard<std::mutex> lock(g_liveStatsMutex);
        g_lowestSpace = where;
    }
}

void PublishLiveStats(void* aManager, void* aLayer)
{
    uint32_t inView = 0, noTexture = 0, leftover = 0;
    const auto* entries = Read<const uint8_t*>(aLayer, kLayerInstances);
    const uint32_t live = Read<uint32_t>(aLayer, kLayerInstanceCount);
    for (uint32_t i = 0; entries && i < live; ++i)
    {
        const auto* instance = Read<const uint8_t*>(entries, i * 16);
        if (!instance)
        {
            continue;
        }
        leftover += BoardsGone(instance) ? 1 : 0;
        if (Read<uint32_t>(instance, kInstanceInView) != 0)
        {
            ++inView;
            noTexture += Read<const void*>(instance, kRequesterTexture) ? 0 : 1;
        }
    }
    double freePercent = -1;
    {
        std::lock_guard<std::mutex> lock(g_tileMutex);
        if (g_tileReady)
        {
            uint64_t freePixels = 0;
            for (uint32_t l = 0; l < kTileLevels; ++l)
            {
                const uint64_t edge = kTopSize >> l;
                freePixels += g_tileFree[l].size() * edge * edge;
            }
            freePercent = 100.0 * static_cast<double>(freePixels) / (static_cast<double>(g_pageW) * g_pageH);
        }
    }
    LockManager(aManager);
    const uint32_t slots = Read<uint32_t>(aManager, kMgrTextureCount), freeSlots = Read<uint32_t>(aManager, kMgrFreeCount);
    UnlockManager(aManager);
    if (freePercent >= 0)
    {
        NoteFreeSpace(freePercent, live, inView, freeSlots);
    }
    // The hook counters start over at each summary; a stretch with a restart in it keeps the last figure.
    static uint64_t lastTicks = 0, lastTsc = 0;
    static uint32_t lastPasses = 0;
    static LARGE_INTEGER lastQpc{};
    static double hookMs = -1;
    uint64_t ticks = 0;
    for (const auto& cost : g_costTsc)
    {
        ticks += cost.load();
    }
    const uint32_t passes = g_costPasses.load();
    const uint64_t tsc = __rdtsc();
    LARGE_INTEGER qpc, freq;
    QueryPerformanceCounter(&qpc);
    QueryPerformanceFrequency(&freq);
    if (lastTsc && passes > lastPasses && ticks >= lastTicks && qpc.QuadPart > lastQpc.QuadPart)
    {
        const double ms = 1000.0 * (qpc.QuadPart - lastQpc.QuadPart) / freq.QuadPart;
        hookMs = static_cast<double>(ticks - lastTicks) / (static_cast<double>(tsc - lastTsc) / ms) / (passes - lastPasses);
    }
    lastTicks = ticks;
    lastPasses = passes;
    lastTsc = tsc;
    lastQpc = qpc;
    const std::string text =
        Fmt("live=%u;in_view=%u;no_texture=%u;leftover=%u;free_space=%.1f;free_slots=%u;slots=%u;hook_ms=%.3f;refused=%llu;refused_signs=%llu;"
            "fallback=%llu;unloaded=%llu;",
            live, inView, noTexture, leftover, freePercent, freeSlots, slots, hookMs,
            static_cast<unsigned long long>(g_totalRefusedInView.load()),
            static_cast<unsigned long long>(g_totalSignsRefusedInView.load()),
            static_cast<unsigned long long>(g_totalToFallback.load()),
            static_cast<unsigned long long>(g_totalGoneWithPicture.load()));
    std::lock_guard<std::mutex> lock(g_liveStatsMutex);
    g_liveStats = text;
    g_liveStatsAt = GetTickCount64();
}

using UnregisterFn = void (*)(void*, void*);
UnregisterFn g_unregisterOriginal = nullptr;

void UnregisterDetour(void* aLayer, void* aComponent)
{
    Cost cost(kCostUnregister);
    if (!t_loadFailed)
    {
        WrapperHandle held{};
        {
            std::lock_guard<std::mutex> lock(g_trackedMutex);
            if (auto it = g_tracked.find(Read<void*>(aComponent, 0)); it != g_tracked.end())
            {
                held = {it->first, it->second.block};
                g_tracked.erase(it);
            }
        }
        NoteGone(Read<const void*>(aComponent, 0));
        Orig(g_unregisterOriginal, aLayer, aComponent);
        if (held.wrapper)
        {
            ReleaseWrapper(held);
        }
        return;
    }
    NoteGone(Read<const void*>(aComponent, 0));
    Orig(g_unregisterOriginal, aLayer, aComponent);
}

using FallbackFn = void (*)(void*, void*);
FallbackFn g_fallbackOriginal = nullptr;

void FallbackDetour(void* aLayer, void* aComponent)
{
    Cost cost(kCostFallback);
    // A redraw queued for an ad coming back into view: when the ad still holds its texture and its boards already show
    // it, that texture still holds the ad's last picture, so the boards keep it until the fresh draw lands instead of
    // dropping to the district image for those frames.
    if (const void* instance = t_redrawInstance)
    {
        // Why a fallback still shows: 0 no texture held, 1 boards never shown a picture, 2 a swap waits for its draw,
        // 3 boards show another texture than the one held, 4 DrawBeforeShow off.
        int why = -1;
        if (!g_drawBeforeShow)
        {
            why = 4;
        }
        else if (!Read<const void*>(instance, kRequesterTexture))
        {
            why = 0;
        }
        else
        {
            std::lock_guard<std::mutex> lock(g_bindMutex);
            auto bound = g_boundTexture.find(instance);
            why = bound == g_boundTexture.end() || bound->second == 0      ? 1
                  : g_pendingBind.count(const_cast<void*>(instance))       ? 2
                  : bound->second != ShownKey(instance)                    ? 3
                                                                           : -1;
        }
        if (why < 0)
        {
            ++g_redrawFallbacksKept;
            return;
        }
        ++g_redrawFallbacksShown;
        ++g_redrawFallbackWhy[why];
    }
    if (g_diagnostics)
    {
        NoteFallback(Read<const void*>(aComponent, 0));
        NoteBoard(Read<const void*>(aComponent, 0));
        // The layer's SetFallbackTextureForComponent is a one-call wrapper round this function, so the caller that
        // says why is two frames up: the chain of three return addresses is the key.
        void* frames[4] = {};
        const USHORT n = RtlCaptureStackBackTrace(1, 4, frames, nullptr);
        const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        uint64_t key = 0;
        for (USHORT i = 1; i < n && i < 4; ++i)
        {
            key = (key << 21) ^ ((reinterpret_cast<uintptr_t>(frames[i]) - base) & 0x1FFFFF);
        }
        std::lock_guard<std::mutex> lock(g_fallbackCallerMutex);
        auto& entry = g_fallbackCallers[key];
        ++entry.count;
        for (USHORT i = 1; i < n && i < 4; ++i)
        {
            entry.rva[i - 1] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(frames[i]) - base);
        }
    }
    ++g_fallbacks;
    ++g_totalFallbacks;
    g_adLayer = aLayer;
    const uint32_t live = Read<uint32_t>(aLayer, kLayerInstanceCount);
    if (live >= AdCap(aLayer))
    {
        ++g_fallbacksAtCap;
    }
    uint32_t seen = g_maxInstances.load();
    while (live > seen && !g_maxInstances.compare_exchange_weak(seen, live))
    {
    }
    Orig(g_fallbackOriginal, aLayer, aComponent);
}

bool ApplyPatch(const Patch& aPatch)
{
    if (build::Is251() && !aPatch.rva251)
    {
        return false;
    }
    auto* at = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + (build::Is251() ? aPatch.rva251 : aPatch.rva);
    const bool own = build::Is251() && std::any_of(std::begin(aPatch.expected251), std::end(aPatch.expected251), [](uint8_t b) { return b != 0; });
    if (std::memcmp(at, own ? aPatch.expected251 : aPatch.expected, aPatch.length) != 0)
    {
        Log(std::string(aPatch.name) + ": unexpected bytes - not game 2.5 or 2.51, not patched");
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(at, aPatch.length, PAGE_EXECUTE_READWRITE, &old))
    {
        Log(std::string(aPatch.name) + ": could not unprotect, not patched");
        return false;
    }
    std::memcpy(at, aPatch.replacement, aPatch.length);
    VirtualProtect(at, aPatch.length, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, aPatch.length);
    Log(std::string(aPatch.name) + ": patched");
    return true;
}

// Every setting as the plugin holds it, for the log's first line and each reload.
std::string SettingsText();

// A setting: from the in-game menu when Mod Settings is installed and the menu has it, otherwise from the ini.
UINT Setting(const wchar_t* aSection, const char* aKey, int aDefault)
{
    int32_t value = 0;
    if (menu::Get(aKey, value))
    {
        return static_cast<UINT>(value);
    }
    const std::string key(aKey);
    return GetPrivateProfileIntW(aSection, std::wstring(key.begin(), key.end()).c_str(), aDefault, g_iniPath.c_str());
}

// The settings that take effect while the game runs. Re-read whenever the ini file or the menu changes.
void ReadRuntimeSettings()
{
    const wchar_t* ini = g_iniPath.c_str();
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(ini, GetFileExInfoStandard, &attributes))
    {
        g_iniWritten = attributes.ftLastWriteTime;
    }
    g_ignoreOcclusion = GetPrivateProfileIntW(L"Ads", L"IgnoreOcclusion", 0, ini) != 0;
    g_retryRefusedBoxes = GetPrivateProfileIntW(L"Ads", L"RetryRefusedBoxes", 1, ini) != 0;
    g_sameAdOnReturn = Setting(L"Ads", "SameAdOnReturn", 1) != 0;
    g_ownAdPerBoard = Setting(L"Ads", "OwnAdPerBoard", 1) != 0;
    g_overrideSetAds = (std::min)(Setting(L"Ads", "OverrideSetAds", 0), 2u);
    g_animatedAds = Setting(L"Ads", "AnimatedAds", 1) != 0;
    g_adVariety = Setting(L"Ads", "AdVariety", 1) != 0;
    g_testPattern = Setting(L"Ads", "TestPattern", 0) != 0;
    g_unusedAds = Setting(L"Ads", "UnusedAds", 1) != 0;
    g_districtGroups = Setting(L"Ads", "DistrictGroups", 1) != 0;
    g_recoverStuckAds = GetPrivateProfileIntW(L"Ads", L"RecoverStuckAds", 1, ini) != 0;
    g_shrinkTextures = GetPrivateProfileIntW(L"Ads", L"ShrinkTextures", 1, ini) != 0;
    g_redrawNewFirst = GetPrivateProfileIntW(L"Ads", L"RedrawNewFirst", 1, ini) != 0;
    g_drawBeforeShow = GetPrivateProfileIntW(L"Ads", L"DrawBeforeShow", 1, ini) != 0;
    wchar_t buffer[64] = {};
    GetPrivateProfileStringW(L"Ads", L"AnimateAbove", L"0", buffer, 64, ini);
    int32_t percent = 0;
    g_animateAboveSetting = menu::Get("AnimateAbove", percent)
                                ? static_cast<float>(percent)
                                : (std::max)(0.0f, (std::min)(100.0f, static_cast<float>(_wtof(buffer))));
    if (g_animateAbove)
    {
        *g_animateAbove = g_animateAboveSetting;
    }
    const wchar_t* keys[] = {L"WatchX", L"WatchY", L"WatchZ", L"WatchRadius"};
    float* targets[] = {&g_watch[0], &g_watch[1], &g_watch[2], &g_watchRadius};
    for (int i = 0; i < 4; ++i)
    {
        GetPrivateProfileStringW(L"Debug", keys[i], L"0", buffer, 64, ini);
        *targets[i] = static_cast<float>(_wtof(buffer));
    }
    UINT spawns = GetPrivateProfileIntW(L"Ads", L"SpawnsPerFrame", 32, ini);
    g_spawnsPerFrame = spawns < 1 ? 1 : (spawns > 64 ? 64 : spawns);
    UINT redraws = GetPrivateProfileIntW(L"Ads", L"RedrawsPerFrame", 14, ini);
    g_redrawsPerFrame = redraws < 1 ? 1 : (redraws > 128 ? 128 : redraws);
    UINT redrawsMax = GetPrivateProfileIntW(L"Ads", L"RedrawsPerFrameMax", 255, ini);
    g_redrawsPerFrameMax = redrawsMax < 1 ? 1 : (redrawsMax > 255 ? 255 : redrawsMax); // the layer's budget is one byte
    UINT signMin = GetPrivateProfileIntW(L"Signs", L"SignMinSize", 256, ini);
    int32_t choice = 0;
    if (menu::Get("SignMinSize", choice)) // 0 the game's own size, then 32 and up
    {
        signMin = choice == 0 ? 0 : 16u << choice;
    }
    uint32_t floorTier = kLowestTier + 1;
    for (uint32_t i = 0; i <= kLowestTier && signMin > 0; ++i)
    {
        if ((kTopSize >> i) <= signMin)
        {
            floorTier = i;
            break;
        }
    }
    g_signFloorTier = floorTier;
}

// Applies a change made in the menu at once, and every 2 s an ini saved since it was read.
void MaybeReloadSettings()
{
    const ULONGLONG now = GetTickCount64();
    const bool fromMenu = menu::g_changed.load(std::memory_order_relaxed) && menu::g_changed.exchange(false);
    if (g_iniPath.empty() || (!fromMenu && now < g_nextIniCheck))
    {
        return;
    }
    g_nextIniCheck = now + 2000;
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!fromMenu && (!GetFileAttributesExW(g_iniPath.c_str(), GetFileExInfoStandard, &attributes) ||
                      CompareFileTime(&attributes.ftLastWriteTime, &g_iniWritten) == 0))
    {
        return;
    }
    ReadRuntimeSettings();
    // Each save starts the watch lines' budget again, so a watch moved mid-session is not muted by an earlier one.
    g_watchLines = 0;
    Log("settings reloaded: " + SettingsText());
}

std::string SettingsText()
{
    return Fmt("Diagnostics %d, SignMinSize %u, PoolSize %u, UpdateBudget %u, AnimateAbove %.1f, AnimatedAds %d, AdVariety %d, UnusedAds %d, TestPattern %d, EffectTextures %u, DistrictGroups %d, RecoverStuckAds %d, RetryRefusedBoxes %d, SameAdOnReturn %d, OwnAdPerBoard %d, OverrideSetAds %u, ShrinkTextures %d, "
               "DrawBeforeShow %d, RedrawNewFirst %d, RedrawsPerFrame %u, RedrawsPerFrameMax %u, SpawnsPerFrame %u, "
               "IgnoreOcclusion %d, Watch (%.1f, %.1f, %.1f) radius %.1f",
               g_diagnostics ? 1 : 0,
               g_signFloorTier.load() <= kLowestTier ? (kTopSize >> g_signFloorTier.load()) : 0u, g_poolSizeSetting, g_updateBudget, g_animateAboveSetting, g_animatedAds ? 1 : 0, g_adVariety ? 1 : 0, g_unusedAds ? 1 : 0, g_testPattern ? 1 : 0, g_effectTextures, g_districtGroups ? 1 : 0, g_recoverStuckAds ? 1 : 0, g_retryRefusedBoxes ? 1 : 0,
               g_sameAdOnReturn ? 1 : 0, g_ownAdPerBoard ? 1 : 0, g_overrideSetAds, g_shrinkTextures ? 1 : 0, g_drawBeforeShow ? 1 : 0, g_redrawNewFirst ? 1 : 0,
               g_redrawsPerFrame, g_redrawsPerFrameMax, g_spawnsPerFrame, g_ignoreOcclusion ? 1 : 0,
               g_watch[0], g_watch[1], g_watch[2], g_watchRadius);
}

// The game's resolution setting, from UserSettings.json: {"name": "Resolution", ..., "value": "2560x1440"}.
bool ReadGameResolution(uint32_t& aW, uint32_t& aH)
{
    wchar_t local[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH))
    {
        return false;
    }
    const std::wstring path = std::wstring(local) + L"\\CD Projekt Red\\Cyberpunk 2077\\UserSettings.json";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    std::string text;
    char buffer[65536];
    DWORD got = 0;
    while (ReadFile(f, buffer, sizeof(buffer), &got, nullptr) && got > 0 && text.size() < (16u << 20))
    {
        text.append(buffer, got);
    }
    CloseHandle(f);
    const size_t name = text.find("\"Resolution\"");
    const size_t value = name == std::string::npos ? name : text.find("\"value\"", name);
    const size_t quote = value == std::string::npos ? value : text.find('"', value + 7);
    return quote != std::string::npos && sscanf_s(text.c_str() + quote + 1, "%ux%u", &aW, &aH) == 2 && aW >= 640 &&
           aH >= 360 && aW <= 16384 && aH <= 16384;
}

// Shifts the 1440p demand to the screen: an ad's wanted size follows its pixels, so a screen with k times the pixel
// edge wants every size log2(k) sizes larger, split between the two neighbouring sizes. Then the smallest page that
// holds it (capped by PoolSize); a plan larger than the largest allowed page is scaled down to fit it.
void PlanPool(uint32_t aOverrideW, uint32_t aOverrideH)
{
    uint32_t w = aOverrideW, h = aOverrideH;
    const char* source = "PoolScreen in the ini";
    if (!w || !h)
    {
        source = "the game's settings";
        if (!ReadGameResolution(w, h))
        {
            source = "the desktop (the game's settings could not be read)";
            w = static_cast<uint32_t>(GetSystemMetrics(SM_CXSCREEN));
            h = static_cast<uint32_t>(GetSystemMetrics(SM_CYSCREEN));
        }
    }
    g_poolScreenW = w;
    g_poolScreenH = h;
    const double shift = std::log2(std::sqrt(static_cast<double>(w) * h / (2560.0 * 1440.0)));
    auto pixels = [](const uint32_t* c) {
        double p = 0;
        for (uint32_t t = 1; t <= kLowestTier; ++t)
        {
            const double edge = static_cast<double>(kTopSize >> t);
            p += c[t] * edge * edge;
        }
        return p;
    };
    // A page's 1440p plan shifted to this screen: k times the pixel edge wants every size log2(k) sizes larger, split
    // between the two neighbouring sizes.
    double counts[kLowestTier + 1] = {};
    auto shiftPlan = [&](uint32_t aPage) {
        for (double& c : counts)
        {
            c = 0;
        }
        for (uint32_t t = 1; t <= kLowestTier; ++t)
        {
            const double target = t - shift;
            const double k = std::floor(target);
            const double f = target - k;
            auto clampTier = [](double v) { return static_cast<uint32_t>(v < 1 ? 1 : (v > kLowestTier ? kLowestTier : v)); };
            counts[clampTier(k)] += (1.0 - f) * kPlan1440[aPage][t];
            counts[clampTier(k + 1)] += f * kPlan1440[aPage][t];
        }
        for (uint32_t t = 1; t <= kLowestTier; ++t)
        {
            g_poolCounts[t] = static_cast<uint32_t>(std::lround(counts[t]));
        }
    };
    const uint32_t pages[4][2] = {{4096, 4096}, {8192, 4096}, {8192, 8192}, {16384, 8192}};
    // A named size is that page and its plan. Auto is the smallest page that holds the busiest places at this screen with
    // kTileFreePercent to spare, so ads out of view keep their textures.
    const double busiest = kBusiestUse1440 * (static_cast<double>(w) * h / (2560.0 * 1440.0));
    const uint32_t largest = g_poolSizeSetting ? g_poolSizeSetting - 1 : 3;
    uint32_t chosen = largest;
    for (uint32_t i = 0; !g_poolSizeSetting && i < largest; ++i)
    {
        if (busiest <= (100.0 - kTileFreePercent) / 100.0 * pages[i][0] * pages[i][1])
        {
            chosen = i;
            break;
        }
    }
    shiftPlan(chosen);
    const double room = kPageFill * pages[chosen][0] * pages[chosen][1];
    const double need = pixels(g_poolCounts);
    if (need > room)
    {
        for (uint32_t t = 1; t <= kLowestTier; ++t)
        {
            g_poolCounts[t] = static_cast<uint32_t>(std::floor(counts[t] * room / need));
        }
    }
    // At least a few of every size, and more of the two smallest, which cost little: distant ads stay at 32 px
    // whatever the screen.
    for (uint32_t t = 1; t <= kLowestTier; ++t)
    {
        g_poolCounts[t] = (std::max)(g_poolCounts[t], t == kLowestTier ? 64u : t == kLowestTier - 1 ? 32u : 2u);
    }
    // Rounding up can still pass the page: take from the largest size until it fits.
    for (uint32_t t = 1; pixels(g_poolCounts) > pages[chosen][0] * static_cast<double>(pages[chosen][1]) && t <= kLowestTier;)
    {
        if (g_poolCounts[t] > 2)
        {
            --g_poolCounts[t];
        }
        else
        {
            ++t;
        }
    }
    g_poolCounts[0] = kTopCount;
    g_pageW = pages[chosen][0];
    g_pageH = pages[chosen][1];
    g_poolPlanText = Fmt("pool planned for %ux%u (from %s), %.2f sizes from 2560x1440; PoolSize %s; textures 2048 to 32 px:",
                         w, h, source, shift, g_poolSizeSetting == 0 ? "Auto" : g_poolSizeSetting == 1 ? "Low"
                                                                     : g_poolSizeSetting == 2 ? "Medium"
                                                                     : g_poolSizeSetting == 3 ? "High" : "Ultra");
    for (uint32_t t = 0; t <= kLowestTier; ++t)
    {
        g_poolCounts[t] = (std::min)(g_poolCounts[t], 1024u);
        g_poolPlanText += Fmt(" %u", g_poolCounts[t]);
    }
    g_poolPlanText += Fmt("; shared page %ux%u, %.1f of %.1f M pixels%s", g_pageW, g_pageH, pixels(g_poolCounts) / 1e6,
                          g_pageW * static_cast<double>(g_pageH) / 1e6, need > room ? " (scaled down to fit)" : "");
    g_poolPlanText += Fmt("; the busiest places are expected to use %.0f M", busiest / 1e6);
}

// Finds AdSystemOverhaul.ini in the DLL's own folder and reads every setting.
void ReadStartSettings()
{
    wchar_t path[MAX_PATH] = {};
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ReadStartSettings), &self);
    if (!self || !GetModuleFileNameW(self, path, MAX_PATH))
    {
        return;
    }
    std::wstring ini(path);
    ini = ini.substr(0, ini.find_last_of(L"\\/") + 1) + L"AdSystemOverhaul.ini";
    g_iniPath = ini;
    ReadRuntimeSettings();
    {
        wchar_t size[16] = {};
        GetPrivateProfileStringW(L"Ads", L"PoolSize", L"Auto", size, 16, ini.c_str());
        g_tileBudget = GetPrivateProfileIntW(L"Ads", L"TileBudget", 1, ini.c_str()) != 0;
        g_poolSizeSetting = _wcsicmp(size, L"Low") == 0 ? 1 : _wcsicmp(size, L"Medium") == 0 ? 2
                          : _wcsicmp(size, L"High") == 0 ? 3 : _wcsicmp(size, L"Ultra") == 0 ? 4 : 0;
        int32_t page = 0;
        if (menu::Get("PoolSize", page)) // the same order: Auto, Low, Medium, High, Ultra
        {
            g_poolSizeSetting = static_cast<uint32_t>(page);
        }
        PlanPool(GetPrivateProfileIntW(L"Debug", L"PoolScreenW", 0, ini.c_str()),
                 GetPrivateProfileIntW(L"Debug", L"PoolScreenH", 0, ini.c_str()));
    }
    g_effectTextures = (std::clamp)(GetPrivateProfileIntW(L"Ads", L"EffectTextures", 24, ini.c_str()), 4u, 64u);
    g_effectFull = (std::clamp)(GetPrivateProfileIntW(L"Ads", L"EffectTexturesFull", 8, ini.c_str()), 3u, 16u);
    g_effectHalf = (std::clamp)(GetPrivateProfileIntW(L"Ads", L"EffectTexturesHalf", 8, ini.c_str()), 4u, 32u);
    {
        const UINT budget = GetPrivateProfileIntW(L"Ads", L"UpdateBudget", 0, ini.c_str());
        g_updateBudget = budget == 0 ? 0 : (std::min)(budget, 100000u);
    }
}

// The hooked functions on 2.51. One that is missing is inlined there: the tick patch and `NoteBoxMove` stand in for those the mod
// needs, and the others only feed the log.
struct Moved
{
    const Target* target;
    uintptr_t rva;
    uint8_t bytes[16];
};
const Moved kMoved251[] = {
#include "Build251.inc"
};

bool Hook(const Target& aTarget, void* aDetour, void** aOriginal)
{
    uintptr_t rva = aTarget.rva;
    const uint8_t* bytes = aTarget.bytes;
    if (build::Is251())
    {
        const auto* moved = std::find_if(std::begin(kMoved251), std::end(kMoved251), [&](const Moved& m) { return m.target == &aTarget; });
        if (moved == std::end(kMoved251))
        {
            Log(std::string(aTarget.name) + ": no function of its own on 2.51");
            return false;
        }
        rva = moved->rva;
        bytes = moved->bytes;
    }
    auto* fn = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + rva;
    if (std::memcmp(fn, bytes, sizeof(aTarget.bytes)) != 0)
    {
        Log(std::string(aTarget.name) + " does not hold the expected bytes - not game 2.5 or 2.51, not hooked");
        return false;
    }
    if (!g_sdk->hooking->Attach(g_handle, fn, aDetour, aOriginal))
    {
        Log(std::string(aTarget.name) + " could not be hooked");
        return false;
    }
    Log(std::string(aTarget.name) + " hooked");
    return true;
}
} // namespace

// For an overlay in another plugin: the latest live ad numbers, as "name=value;" pairs, with "age" in milliseconds.
// Returns the length written, 0 while Diagnostics is off, before the first sample or when the buffer is too small.
RED4EXT_C_EXPORT uint32_t AdSystemOverhaul_LiveStats(char* aOut, uint32_t aSize)
{
    std::lock_guard<std::mutex> lock(g_liveStatsMutex);
    if (!g_diagnostics || !aOut || g_liveStats.empty())
    {
        return 0;
    }
    const std::string text = g_liveStats + Fmt("age=%llu;", static_cast<unsigned long long>(GetTickCount64() - g_liveStatsAt));
    if (text.size() >= aSize)
    {
        return 0;
    }
    std::memcpy(aOut, text.c_str(), text.size() + 1);
    return static_cast<uint32_t>(text.size());
}

RED4EXT_C_EXPORT void RED4EXT_CALL Query(RED4ext::v1::PluginInfo* aInfo)
{
    aInfo->name = L"AdSystemOverhaul";
    aInfo->author = L"Spuddeh";
    aInfo->version = RED4EXT_V1_SEMVER(1, 3, 0);
    aInfo->runtime = RED4EXT_V1_RUNTIME_VERSION_INDEPENDENT;
    aInfo->sdk = RED4EXT_V1_SDK_VERSION_CURRENT;
}

RED4EXT_C_EXPORT uint32_t RED4EXT_CALL Supports()
{
    return RED4EXT_API_VERSION_1;
}

RED4EXT_C_EXPORT bool RED4EXT_CALL Main(RED4ext::v1::PluginHandle aHandle,
                                        RED4ext::v1::EMainReason aReason, const RED4ext::v1::Sdk* aSdk)
{
    switch (aReason)
    {
    case RED4ext::v1::EMainReason::Load:
        g_sdk = aSdk;
        g_handle = aHandle;
        Log(build::Is251() ? "game build: 2.51" : "game build: 2.5 addresses");
        {
            // [Plugin] Enabled=0: load and hook nothing, for measuring the game without the plugin. Read at start.
            wchar_t dll[MAX_PATH] = {};
            HMODULE self = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&ReadStartSettings), &self);
            if (self && GetModuleFileNameW(self, dll, MAX_PATH))
            {
                std::wstring folder(dll);
                folder = folder.substr(0, folder.find_last_of(L"\\/") + 1);
                // A test build left beside the release hooks the same functions; only one of the two may load.
                const std::wstring old = folder + L"..\\AdvertResolution\\AdvertResolution.dll";
                if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES)
                {
                    Log(Fmt("Ad System Overhaul %s: red4ext/plugins/AdvertResolution holds a test build of this mod. "
                            "Delete that folder; until then nothing is hooked or patched", kModVersion));
                    break;
                }
                const std::wstring path = folder + L"AdSystemOverhaul.ini";
                if (GetPrivateProfileIntW(L"Plugin", L"Enabled", 1, path.c_str()) == 0)
                {
                    Log(Fmt("Ad System Overhaul %s: Enabled=0 in the ini, nothing hooked or patched", kModVersion));
                    break;
                }
                g_iniPath = path;
                menu::ReadSaved();
                g_diagnostics = Setting(L"Plugin", "Diagnostics", 0) != 0;
            }
        }
        Log(ReportNotes(aSdk, "Ad System Overhaul", kModVersion, g_diagnostics));
        if (menu::g_installed)
        {
            RED4ext::CRTTISystem::Get()->AddPostRegisterCallback(&menu::AddPage);
        }
        // Hooks prefixed with g_diagnostics only feed the log: the mod works the same without them.
        Hook(kInitialize, reinterpret_cast<void*>(&InitializeDetour), reinterpret_cast<void**>(&g_initializeOriginal));
        Hook(kUploadTexture, reinterpret_cast<void*>(&UploadTextureDetour), reinterpret_cast<void**>(&g_uploadTextureOriginal));
        Hook(kPick, reinterpret_cast<void*>(&PickDetour), reinterpret_cast<void**>(&g_pickOriginal));
        if (g_diagnostics) Hook(kAcquire, reinterpret_cast<void*>(&AcquireDetour), reinterpret_cast<void**>(&g_acquireOriginal));
        Hook(kFallback, reinterpret_cast<void*>(&FallbackDetour), reinterpret_cast<void**>(&g_fallbackOriginal));
        if (g_diagnostics) Hook(kSetRtDynamic, reinterpret_cast<void*>(&SetRtDynamicDetour), reinterpret_cast<void**>(&g_setRtDynamicOriginal));
        if (g_diagnostics) Hook(kSetRtTexture, reinterpret_cast<void*>(&SetRtTextureDetour), reinterpret_cast<void**>(&g_setRtTextureOriginal));
        Hook(kInFrustum, reinterpret_cast<void*>(&InFrustumDetour), reinterpret_cast<void**>(&g_inFrustumOriginal));
        Hook(kLayerDraw, reinterpret_cast<void*>(&LayerDrawDetour), reinterpret_cast<void**>(&g_layerDrawOriginal));
        Hook(kPopDraw, reinterpret_cast<void*>(&PopDrawDetour), reinterpret_cast<void**>(&g_popDrawOriginal));
        Hook(kAddRedraw, reinterpret_cast<void*>(&AddRedrawDetour), reinterpret_cast<void**>(&g_addRedrawOriginal));
        Hook(kReleaseTexture, reinterpret_cast<void*>(&ReleaseTextureDetour),
             reinterpret_cast<void**>(&g_releaseTextureOriginal));
        Hook(kReplaceTexture, reinterpret_cast<void*>(&ReplaceTextureDetour),
             reinterpret_cast<void**>(&g_replaceTextureOriginal));
        Hook(kRefreshAdTargets, reinterpret_cast<void*>(&RefreshAdDetour), reinterpret_cast<void**>(&g_refreshAdOriginal));
        Hook(kRefreshSignTargets, reinterpret_cast<void*>(&RefreshSignDetour),
             reinterpret_cast<void**>(&g_refreshSignOriginal));
        if (g_diagnostics) Hook(kCreateInstance, reinterpret_cast<void*>(&CreateInstanceDetour),
             reinterpret_cast<void**>(&g_createInstanceOriginal));
        if (g_diagnostics) Hook(kQobIsVisible, reinterpret_cast<void*>(&QobIsVisibleDetour), reinterpret_cast<void**>(&g_qobIsVisibleOriginal));
        Hook(kQobUpdate, reinterpret_cast<void*>(&QobUpdateDetour), reinterpret_cast<void**>(&g_qobUpdateOriginal));
        if (g_diagnostics) Hook(kDoCullQob, reinterpret_cast<void*>(&DoCullDetour), reinterpret_cast<void**>(&g_doCullOriginal));
        Hook(kQobCullJob, reinterpret_cast<void*>(&CullJobDetour), reinterpret_cast<void**>(&g_cullJobOriginal));
        if (g_diagnostics) Hook(kQobSwap, reinterpret_cast<void*>(&SwapDetour), reinterpret_cast<void**>(&g_swapOriginal));
        if (g_diagnostics) Hook(kQobPending, reinterpret_cast<void*>(&PendingDetour), reinterpret_cast<void**>(&g_pendingOriginal));
        Hook(kUpdateVisBox, reinterpret_cast<void*>(&UpdateVisBoxDetour), reinterpret_cast<void**>(&g_updateVisBoxOriginal));
        if (g_diagnostics)
        {
            Hook(kComponentUpdateVisBox, reinterpret_cast<void*>(&ComponentUpdateVisBoxDetour),
                 reinterpret_cast<void**>(&g_componentUpdateVisBoxOriginal));
        }
        Hook(kReleaseOutOfView, reinterpret_cast<void*>(&ReleaseDetour), reinterpret_cast<void**>(&g_releaseOriginal));
        PatchCanSpawnSlot();
        PatchFindForRemovalSlot();
        PatchSignCanSpawnSlot();
        if (g_diagnostics)
        {
            PatchSignFrustumUpdateSlot();
            Hook(kSignInFrustum, reinterpret_cast<void*>(&SignInFrustumDetour),
                 reinterpret_cast<void**>(&g_signInFrustumOriginal));
        }
        PatchLayerDtorSlot("ad layer", kAdLayerVtableRva, kAdLayerDtorRva, reinterpret_cast<void*>(&AdLayerDtorSlot),
                           &g_adLayerDtorOriginal);
        PatchLayerDtorSlot("street sign layer", kSignLayerVtableRva, kSignLayerDtorRva,
                           reinterpret_cast<void*>(&SignLayerDtorSlot), &g_signLayerDtorOriginal);
        Hook(kAcquireAd, reinterpret_cast<void*>(&AcquireAdDetour), reinterpret_cast<void**>(&g_acquireAdOriginal));
        Hook(kNodeGetGroup, reinterpret_cast<void*>(&NodeGetGroupDetour), reinterpret_cast<void**>(&g_nodeGetGroupOriginal));
        Hook(kComponentGetGroup, reinterpret_cast<void*>(&ComponentGetGroupDetour),
             reinterpret_cast<void**>(&g_componentGetGroupOriginal));
        Hook(kSpecificAd, reinterpret_cast<void*>(&SpecificAdDetour), reinterpret_cast<void**>(&g_specificAdOriginal));
        Hook(kSpecificComponentAd, reinterpret_cast<void*>(&SpecificComponentAdDetour),
             reinterpret_cast<void**>(&g_specificComponentAdOriginal));
        Hook(kSetAd, reinterpret_cast<void*>(&SetAdDetour), reinterpret_cast<void**>(&g_setAdOriginal));
        Hook(kSetComponentAd, reinterpret_cast<void*>(&SetComponentAdDetour),
             reinterpret_cast<void**>(&g_setComponentAdOriginal));
        Hook(kRegister, reinterpret_cast<void*>(&RegisterDetour), reinterpret_cast<void**>(&g_registerOriginal));
        Hook(kLoadFailed, reinterpret_cast<void*>(&LoadFailedDetour), reinterpret_cast<void**>(&g_loadFailedOriginal));
        // Always on: AdVariety forgets a board when its sector unloads.
        Hook(kUnregister, reinterpret_cast<void*>(&UnregisterDetour), reinterpret_cast<void**>(&g_unregisterOriginal));
        Hook(kSignFallback, reinterpret_cast<void*>(&SignFallbackDetour), reinterpret_cast<void**>(&g_signFallbackOriginal));
        Hook(kVisibility, reinterpret_cast<void*>(&VisibilityDetour), reinterpret_cast<void**>(&g_visibilityOriginal));
        Hook(kWantedTier, reinterpret_cast<void*>(&WantedTierDetour), reinterpret_cast<void**>(&g_wantedTierOriginal));
        Hook(kDrawJob, reinterpret_cast<void*>(&DrawJobDetour), reinterpret_cast<void**>(&g_drawJobOriginal));
        Hook(kTierHasFree, reinterpret_cast<void*>(&TierHasFreeDetour), reinterpret_cast<void**>(&g_tierHasFreeOriginal));
        {
            ReadStartSettings();
            Log(Fmt("Ad System Overhaul %s, settings: ", kModVersion) + SettingsText());
            Log(menu::g_installed ? "settings page: in Mod Settings, whose values replace the ini's"
                : menu::g_tooOld  ? "settings page: none, this Mod Settings is too old for it (0.2.31 or newer is needed); the ini is used"
                                  : "settings page: none, Mod Settings is not installed; the ini is used");
            g_capCheckPatched = ApplyPatch(g_capCheckPatch);
            Log(Fmt("live ad cap: %s (game default 50); occlusion answers %s; refused box moves %s",
                    g_capCheckPatched ? "none" : "255, its check was not patched",
                    g_ignoreOcclusion ? "ignored, frustum test only" : "used, as the game does",
                    g_retryRefusedBoxes ? "retried" : "left, as the game does"));
            if (g_watchRadius > 0)
            {
                Log(Fmt("watching ad nodes within %.1f m of (%.1f, %.1f, %.1f)", g_watchRadius, g_watch[0], g_watch[1],
                        g_watch[2]));
            }
            ApplyPatch(g_instanceCapPatch);
        }
        Log(Fmt("live sign cap: %s (game default 40)", g_capCheckPatched ? "none" : "255, its check was not patched"));
        ApplyPatch(g_signCapPatch);
        {
            // The page edges are the float immediates of two movs: 4096.0f is 0x45800000, 8192.0f 0x46000000.
            // On 2.51 the movs write to the stack and are two bytes shorter.
            auto setEdge = [](Patch& aPatch, uint32_t aEdge) {
                const float edge = static_cast<float>(aEdge);
                if (build::Is251())
                {
                    std::memcpy(aPatch.replacement, aPatch.expected251, 4);
                    std::memcpy(&aPatch.replacement[4], &edge, sizeof(edge));
                    aPatch.length = 8;
                    return;
                }
                std::memcpy(&aPatch.replacement[6], &edge, sizeof(edge));
            };
            setEdge(g_pageWPatch, g_pageW);
            setEdge(g_pageHPatch, g_pageH);
            Log(g_poolPlanText);
        }
        if (g_diagnostics)
        {
            Hook(kEffectAcquire, reinterpret_cast<void*>(&EffectAcquireDetour), reinterpret_cast<void**>(&g_effectAcquireOriginal));
            Hook(kEffectAvailable, reinterpret_cast<void*>(&EffectAvailableDetour),
                 reinterpret_cast<void**>(&g_effectAvailableOriginal));
        }
        if (g_effectFull > 3 || g_effectHalf > 4)
        {
            g_effectBigPatch.replacement[5] = static_cast<uint8_t>(g_effectFull);
            g_effectBigPatch.replacement[6] = static_cast<uint8_t>(g_effectHalf);
            ApplyPatch(g_effectBigPatch);
            Log(Fmt("effect textures: %u full-size (game 3), %u half-size (game 4)", g_effectFull, g_effectHalf));
        }
        if (g_effectTextures > 4)
        {
            const uint32_t quarter = (std::clamp)(g_effectTextures, 6u, kEffectQuarter);
            g_effectPoolPatch.replacement[4] = static_cast<uint8_t>(quarter);
            g_effectSmallPatch.replacement[1] = static_cast<uint8_t>(g_effectTextures);
            ApplyPatch(g_effectPoolPatch);
            ApplyPatch(g_effectSmallPatch);
            Log(Fmt("effect textures: %u quarter-size (game 6), %u of each smaller size (game 4)", quarter, g_effectTextures));
        }
        g_growthCheckPatched = build::Is251() ? PatchTick251() : ApplyPatch(g_growthCheckPatch);
        if (g_updateBudget)
        {
            std::memcpy(&g_updateBudgetPatch.replacement[2], &g_updateBudget, sizeof(g_updateBudget));
            ApplyPatch(g_updateBudgetPatch);
            Log(Fmt("fluff layer update budget: %u a frame (game 128)", g_updateBudget));
        }
        if (void* page = AllocateNearExe())
        {
            g_animateAbove = static_cast<float*>(page);
            *g_animateAbove = g_animateAboveSetting;
            const uintptr_t next = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + (build::Is251() ? g_animatePatch.rva251 : g_animatePatch.rva) + 7;
            const int32_t disp = static_cast<int32_t>(reinterpret_cast<intptr_t>(page) - static_cast<intptr_t>(next));
            std::memcpy(&g_animatePatch.replacement[3], &disp, sizeof(disp));
            if (build::Is251()) // the same comparison, of xmm7
            {
                g_animatePatch.replacement[2] = 0x3d;
            }
            if (!ApplyPatch(g_animatePatch))
            {
                g_animateAbove = nullptr;
            }
        }
        else
        {
            Log("animated ad pause threshold: no page within reach of the exe, the game's 8% stays");
        }
        ApplyPatch(g_pageWPatch);
        ApplyPatch(g_pageHPatch);
        Log("wanted tier: matched to the current screen");
        {
            RED4ext::v1::GameState running{};
            running.OnEnter = &OnGameRunning;
            g_sdk->gameStates->Add(g_handle, RED4ext::EGameStateType::Running, &running);
        }
        break;
    case RED4ext::v1::EMainReason::Unload:
        Log(Fmt("session: %llu picks, %llu smaller than wanted, %llu with no texture, %llu fallbacks",
                g_totalPicks.load(), g_totalDowngrades.load(), g_totalFails.load(), g_totalFallbacks.load()));
        break;
    }
    return true;
}
