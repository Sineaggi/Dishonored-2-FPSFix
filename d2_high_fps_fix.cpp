#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <bcrypt.h>
#include <tlhelp32.h>
#include <dbghelp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <limits>
#include <execution>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "frame_cap.h"

// Tracy zones through the shared D2Tracy.asi client (re-corpus); no-ops when
// it is not loaded. D2_ZONE_BEGIN/END bracket straight-line phases. Frame
// marks come from D2Tracy itself (per Present).
#include "d2tracy_client.h"
inline ::d2t::Ctx D2ZoneBegin(const char* name, const char* file, uint32_t line) {
    ::d2t::Api& api = ::d2t::api();
    if (!api.ok) {
        return {};
    }
    return api.zone_begin_alloc(api.alloc_srcloc_name(line, file, strlen(file), name, strlen(name),
                                                      name, strlen(name), 0), 1);
}
inline void D2ZoneEnd(::d2t::Ctx ctx) {
    if (::d2t::api().ok) {
        ::d2t::api().zone_end(ctx);
    }
}
#define D2_ZONE_BEGIN(ctx, name) const ::d2t::Ctx ctx = D2ZoneBegin(name, __FILE__, __LINE__)
#define D2_ZONE_END(ctx) D2ZoneEnd(ctx)
#define D2_FRAME(name) ((void)0)
#include "joint_pose_interpolation.h"

// Exported to other mods; see D2RW_MaterialTextures.
// Version 2 keeps the version 1 size and layout (albedoViewFormat was reserved).
struct D2RWMaterialTextures {
    std::uint32_t version;       // 2
    std::uint32_t flags;         // D2RW_MATERIAL_* below
    void* albedoView;            // arkImageView*
    void* albedoSRV;             // ID3D11ShaderResourceView*, null until the game binds it
    void* albedoResource;        // ID3D11Resource* (Texture2D/3D); null while not resident
    float alphaRef;              // 0.5 (r_DefaultAlphaTest)
    std::uint32_t albedoViewFormat;  // DXGI_FORMAT the game's SRV uses (0 = none/unsupported)
};
static_assert(sizeof(D2RWMaterialTextures) == 40, "D2RWMaterialTextures layout");
enum : std::uint32_t {
    D2RW_MATERIAL_ALPHA_TEST = 1,        // material +0x4B bit 4
    D2RW_MATERIAL_DEFAULT_VALUE = 2,     // no diffuseMap parameter; the decl default is used
    D2RW_MATERIAL_NOT_RESIDENT = 4,      // the image exists but has no D3D resource yet (not
                                         // created, purged, or mid re-create by the streamer);
                                         // it appears once the game streams it in
    D2RW_MATERIAL_NO_IMAGE = 8,          // the diffuse value has no view or no idImage
};
std::uint32_t ArkImageViewSrvFormat(const unsigned char* view);
extern "C" __declspec(dllexport) bool D2RW_MaterialTextures(const void* material,
                                                            D2RWMaterialTextures* out);

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

namespace {

template <typename T>
T ReadAt(const unsigned char* base, std::size_t offset) {
    T value{};
    memcpy(&value, base + offset, sizeof(value));
    return value;
}

constexpr std::uintptr_t kClockOffset = 0x2E7428;
constexpr std::uintptr_t kScaledTimeOffset = 0x68;
constexpr std::uintptr_t kSimulationTimeOffset = 0xB8;

// Clock time-scale fields from the clock update (GOG FUN_14007D8B0), read only
// for the time-scale diagnostic. Timers 2-4 each blend toward a target scale;
// the frame's tick count is derived from the larger of timers 3 and 4, and the
// simulation delta is that tick count times the step divided by that scale.
constexpr std::size_t kClockScaledTimerScaleOffset = 0x74;
constexpr std::size_t kClockSimulationTimerScaleOffset = 0xC0;
constexpr std::size_t kClockSimulationTimerTargetScaleOffset = 0xE8;
constexpr std::size_t kClockTimer3ScaleOffset = 0x110;
constexpr std::size_t kClockTimer3TargetScaleOffset = 0x138;
constexpr std::size_t kClockTimer4ScaleOffset = 0x160;
constexpr std::size_t kClockTimer4TargetScaleOffset = 0x188;
constexpr std::size_t kClockFrameTickCountOffset = 0x198;

// arkGameLogicManager is embedded in idGameLocal. It owns one state object per
// arkGameLogicStateIds_t value and an idList stack of active state ids.
constexpr std::uintptr_t kGameLogicManagerOffset = 0x1F6EC8;
constexpr std::size_t kGameLogicOwnerOffset = 0x08;
constexpr std::size_t kGameLogicStatesOffset = 0x18;
constexpr std::size_t kGameLogicStackDataOffset = 0x528;
constexpr std::size_t kGameLogicStackCountOffset = 0x530;
constexpr std::uint32_t kGameLogicStackLimit = 32;
constexpr std::int32_t kGameLogicStateInGame = 1;
constexpr std::int32_t kGameLogicStateCinematic = 5;
constexpr std::int32_t kGameLogicStateCount = 17;

// The clock is an array of 0x50-byte timers (0 real, 1 scaled, 2 simulation)
// whose delta is at +0x28; idGameLocal vtable slot 28 returns timer[index].
// With g_fixMouseSensibility=1 the mouse-look scaler divides the look input by
// timer 0's delta, the real frame time, while the view later turns by that
// rate times the simulation delta. Reading timer 2 instead makes the two cancel
// on every game frame, whatever the frame rate or tick count.
constexpr std::size_t kGameClockDeltaVtableSlot = 28;
constexpr std::uintptr_t kSimulationTimerDeltaOffset = 0xC8;
constexpr unsigned char kExpectedMouseLookDeltaSite[21] = {
    0x49, 0x8D, 0x53, 0x08,              // lea rdx,[r11+8]
    0x45, 0x33, 0xC0,                    // xor r8d,r8d       ; timer 0
    0x48, 0x8B, 0x01,                    // mov rax,[rcx]
    0xFF, 0x90, 0xE0, 0x00, 0x00, 0x00,  // call [rax+0xE0]   ; delta accessor
    0xF3, 0x44, 0x0F, 0x10, 0x08,        // movss xmm9,[rax]
};
constexpr std::size_t kMouseLookDeltaPatchOffset = 7;
constexpr std::size_t kMouseLookDeltaPatchLength = 9;

// The view-copy routine is byte-identical in every supported layout profile.
constexpr unsigned char kExpectedCopyViewBytes[32] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
    0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x41,
    0x56, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x02, 0x4C,
    0x8B, 0xF2, 0x48, 0x8B, 0xF1, 0x89, 0x01, 0x0F,
};

constexpr std::size_t kAbsoluteJumpLength = 14;
constexpr std::size_t kMaximumHookLength = 32;

// Executable-specific addresses and entry signatures. Everything else the
// plugin touches (object layouts, field offsets, the view-copy body) is shared
// by every supported build of Dishonored 2 1.77.9.0.
struct VtableLayout {
    std::uintptr_t rva;
    std::array<std::uintptr_t, 4> targets;
};


struct HookSiteLayout {
    std::uintptr_t rva;
    // Leading whole instructions copied into the trampoline. They must be
    // position-independent and cover at least the 14-byte absolute jump.
    std::size_t length;
    std::array<unsigned char, kMaximumHookLength> bytes;
};

struct GameBuildLayout {
    const char* name;
    std::array<unsigned char, 32> sha256;
    std::uintptr_t gamePointerRva;
    VtableLayout gameVtable;
    std::uintptr_t frameSpinningRva;
    std::uintptr_t tripleBufferingRva;
    std::uintptr_t fixMouseSensibilityRva;
    // idCVar object for com_timeScaler, which despite its name is the menu's
    // frame-rate limiter: the frame spinner waits (1/30 s) / value. The name
    // pointer is checked at runtime before the value is ever written.
    std::uintptr_t frameLimiterCvarRva;
    std::uintptr_t copyViewRva;
    std::uintptr_t copyCallsiteRva;
    HookSiteLayout renderModelGpuCopy;
    VtableLayout renderModelStaticVtable;
    VtableLayout skinnedModelVtable;
    HookSiteLayout skinnedPoseUpload;
    // The Steam pose-upload function returns a bool in AL only, leaving the
    // upper bits of RAX unspecified.
    bool skinnedPoseUploadReturnsByte;
    // Builds where the shadow caster-list builders have not been located
    // force ShadowTransforms off instead of failing the whole plugin.
    bool shadowCasterBuildSupported;
    std::array<HookSiteLayout, 2> shadowCasterBuild;
    // Source-level transform layer (SourceLevelTransforms). Builds where the
    // render-world flush and render-model MarkDirty/Commit have not been
    // located leave this unsupported and the layer disables itself.
    bool sourceLevelSupported;
    // idRenderWorldLocal vtable; the flush slot commits every dirty render
    // model (rebuilding +0x20/+0xA0) once per rendered frame.
    VtableLayout renderWorldVtable;
    std::size_t renderWorldFlushSlot;
    std::uintptr_t renderWorldFlushRva;
    // Shared idRenderModelStatic/arkSkinnedRenderModel MarkDirty (vtable
    // +0x28) and Commit (vtable +0xC0).
    std::size_t renderModelMarkDirtySlot;
    std::uintptr_t renderModelMarkDirtyRva;
    std::size_t renderModelCommitSlot;
    std::uintptr_t renderModelCommitRva;
    // Entry signatures checked before any vtable slot is replaced.
    std::array<unsigned char, 16> renderWorldFlushBytes;
    std::array<unsigned char, 16> renderModelMarkDirtyBytes;
    std::array<unsigned char, 16> renderModelCommitBytes;
    // arkRenderModelAssembly: its MarkDirty (vtable +0x28) recomposes each
    // part's origin/axis/scale from the assembly transform and then calls the
    // part's own (static) MarkDirty. Hooked for diagnostics only.
    VtableLayout assemblyVtable;
    std::uintptr_t assemblyMarkDirtyRva;
    std::array<unsigned char, 16> assemblyMarkDirtyBytes;
    // Load-screen "press a key" gate: the static idCommonLocal object, its
    // vtable, the prompt callback handle (-1 when no prompt is armed) and the
    // flag byte whose bit 1 (value 2) lets the loading loop continue.
    bool autoContinueSupported;
    std::uintptr_t commonObjectRva;
    std::uintptr_t commonVtableRva;
    std::size_t commonLoadPromptHandleOffset;
    std::size_t commonLoadFlagsOffset;
    // arkGameLogicStateCinematic vtable, checked before the cutscene state is
    // trusted by FullInterpolationInCutscenes.
    VtableLayout cinematicGameLogicStateVtable;
    // g_fixMouseSensibility's timer-0 delta call in the mouse-look scaler, and
    // the idGameLocal clock-delta accessor it reaches through vtable slot 28.
    std::uintptr_t mouseLookDeltaSiteRva;
    std::uintptr_t clockDeltaAccessorRva;
};

constexpr GameBuildLayout kGogLayout = {
    "GOG 1.77.9.0",
    {
        0xC3, 0x15, 0x0F, 0x9F, 0x2D, 0x9B, 0xF9, 0x67,
        0xD2, 0x3C, 0xA6, 0xA7, 0x9B, 0xB3, 0x27, 0x03,
        0xB9, 0x01, 0x16, 0x85, 0x4A, 0xAD, 0x98, 0x92,
        0xC7, 0xFC, 0x1F, 0x46, 0xA1, 0x06, 0x02, 0x93,
    },
    0x288D608,
    {0x1F02138, {0xA2F190, 0xA3EF00, 0xA3EEF0, 0xA38740}},
    0x288E958,
    0x359E228,
    0x3BF2FA8,
    // Inferred from the Steam registration order (com_timeScaler is constructed
    // 0x80 bytes before com_disableFrameSpinning); unverified on GOG, so the
    // runtime name check decides whether it is used.
    0x288E8B0,
    0x64A90,
    0xA395A6,
    {0x3ACD00, 19, {
        0x48, 0x89, 0x5C, 0x24, 0x08,
        0xF3, 0x0F, 0x11, 0x54, 0x24, 0x18,
        0x57,
        0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00,
    }},
    {0x1E55208, {0x224400, 0x2243F0, 0x2243E0, 0x2DA6D0}},
    {0x1E55008, {0x224400, 0x2243F0, 0x2243E0, 0x2CF590}},
    {0x2D0C80, 17, {
        0x48, 0x89, 0x74, 0x24, 0x20,
        0x57,
        0x48, 0x83, 0xEC, 0x40,
        0x80, 0xB9, 0xB1, 0x1F, 0x00, 0x00, 0x00,
    }},
    false,
    true,
    {{
        {0x3CA3B0, 15, {
            0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10,
            0x48, 0x89, 0x4C, 0x24, 0x08,
        }},
        {0x3CACE0, 15, {
            0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10,
            0x48, 0x89, 0x4C, 0x24, 0x08,
        }},
    }},
    // Source-level layer and load-screen gate: not mapped for GOG.
    false, {}, 0, 0, 0, 0, 0, 0, {}, {}, {}, {}, 0, {},
    false, 0, 0, 0, 0,
    {0x1EDECF8, {0x8D60F0, 0x8D61C0, 0x8D38A0, 0x8D6230}},
    0x9607F7,
    0xA3FD00,
};

// Steam build 17576867 (FileVersion 1.77.9.0, PE timestamp 0x67A50CDE). The
// executable is not SteamStub-wrapped; it is a separate link of the same
// source, so object layouts match GOG but code and data addresses do not.
constexpr GameBuildLayout kSteamLayout = {
    "Steam 1.77.9.0",
    {
        0xB6, 0x71, 0xF8, 0x24, 0x94, 0x22, 0x86, 0x2B,
        0xF5, 0x57, 0xD0, 0x0A, 0xAB, 0x2F, 0x4B, 0xB6,
        0x71, 0xED, 0x45, 0x15, 0xCC, 0x10, 0xAD, 0x8A,
        0x8A, 0x9D, 0xEC, 0xAD, 0x84, 0x51, 0x61, 0x80,
    },
    0x39A5290,
    {0x1C940A8, {0x8A5F60, 0x8A88E0, 0x8A88F0, 0x8ACDF0}},
    0x25B1EA8,
    0x32FA908,
    0x3992158,
    0x25B1E00,
    0x444C0,
    0x8AC8EF,
    {0x319560, 16, {
        0x48, 0x89, 0x5C, 0x24, 0x10,
        0x48, 0x89, 0x6C, 0x24, 0x18,
        0x48, 0x89, 0x74, 0x24, 0x20,
        0x57,
    }},
    {0x1B0DD88, {0x1BD8A0, 0x1BE8C0, 0x1BDD40, 0x2681F0}},
    {0x1B0D628, {0x1BD8A0, 0x1BE8C0, 0x1BDD40, 0x25D690}},
    {0x25F930, 17, {
        0x48, 0x89, 0x5C, 0x24, 0x10,
        0x57,
        0x48, 0x83, 0xEC, 0x20,
        0x80, 0xB9, 0xB1, 0x1F, 0x00, 0x00, 0x00,
    }},
    true,
    false,
    {},
    true,
    {0x1B08868, {0x238A50, 0x239790, 0x239120, 0x2396D0}},
    0xD8,
    0x239180,
    0x28,
    0x235880,
    0xC0,
    0x235680,
    {0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7,
     0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48},
    {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
     0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57},
    {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C,
     0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57},
    {0x1B03BC8, {0x1BD8A0, 0x1BE8C0, 0x1BDD40, 0x1BC810}},
    0x1BD1B0,
    {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C,
     0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x41},
    true,
    0x25AF110,
    0x1AC4D88,
    0x12D8,
    0x19A0,
    {0x1C60128, {0x789E20, 0x78A300, 0x7897D0, 0x78A870}},
    0x7FB644,
    0x8A8980,
};

constexpr std::array<const GameBuildLayout*, 2> kKnownLayouts = {
    &kGogLayout, &kSteamLayout,
};

constexpr bool KnownLayoutHookLengthsAreValid() {
    for (const GameBuildLayout* layout : kKnownLayouts) {
        if (layout->renderModelGpuCopy.length < kAbsoluteJumpLength ||
            layout->renderModelGpuCopy.length > kMaximumHookLength ||
            layout->skinnedPoseUpload.length < kAbsoluteJumpLength ||
            layout->skinnedPoseUpload.length > kMaximumHookLength) {
            return false;
        }
    }
    return true;
}
static_assert(KnownLayoutHookLengthsAreValid(),
              "Every hook must fit an absolute jump and the patch buffer");

constexpr std::size_t kCVarIntegerOffset = 0x28;
constexpr std::size_t kCVarFloatOffset = 0x2C;
constexpr std::size_t kCVarNameOffset = 0x30;
constexpr char kFrameLimiterCvarName[] = "com_timeScaler";
// com_timeScaler 1.0 is 30 FPS; the cvar is registered with range 0.1..10.
constexpr int kFrameLimiterBaseFps = 30;
constexpr int kMinimumMaxFps = 30;
constexpr int kMaximumMaxFps = 300;

// Selected by VerifyExecutableLayout before any hook is installed.
const GameBuildLayout* g_layout = &kGogLayout;

constexpr std::size_t kRenderModelSize = 0x1CD0;
constexpr std::size_t kRenderModelMatrixOffset = 0x20;
constexpr std::size_t kRenderModelPreviousMatrixOffset = 0x60;
constexpr std::size_t kRenderModelInverseMatrixOffset = 0xA0;
constexpr std::size_t kRenderModelPreviousInverseMatrixOffset = 0xE0;
constexpr std::size_t kRenderModelViewMatrixOffset = 0x120;
constexpr std::size_t kRenderModelPreviousViewMatrixOffset = 0x160;
constexpr std::size_t kRenderModelMvpMatrixOffset = 0x1A0;
constexpr std::size_t kRenderModelPreviousMvpMatrixOffset = 0x1E0;
constexpr std::size_t kRenderModelDepthHackOffset = 0x18B8;
constexpr std::size_t kRenderModelOwnerOffset = 0x1C50;
constexpr std::size_t kRenderModelWorldOffset = 0x1BF8;
constexpr std::size_t kRenderModelHandleOffset = 0x1C18;
constexpr std::size_t kRenderWorldModelArrayOffset = 0x20538;
// idList count (low 24 bits) of the model-pointer array.
constexpr std::size_t kRenderWorldModelCountOffset = 0x20540;
// Model committed together with its owner by the flush (0x2395A0).
constexpr std::size_t kRenderModelLinkedModelOffset = 0x1930;
// Byte set to 1 by the arkRenderModelAssembly constructor on its parts.
constexpr std::size_t kRenderModelAssemblyPartOffset = 0x1C60;
constexpr std::uint32_t kRenderModelDirtyTransform = 0x01;
constexpr std::size_t kSourceTrackCapacity = 8192;
constexpr std::size_t kSourceTrackProbeLimit = 64;
constexpr std::size_t kSourceDirtyCapacity = 32768;
// Ticks a tracked model may go without a commit before its committed matrix is
// restored and the track is dropped.
constexpr std::uint32_t kSourceIdleTicksBeforeDrop = 3;

constexpr std::size_t kShadowCasterBuildHookLength = 15;
constexpr unsigned char
    kExpectedShadowCasterBuildBytes[2][kShadowCasterBuildHookLength] = {
    {0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10,
     0x48, 0x89, 0x4C, 0x24, 0x08},
    {0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10,
     0x48, 0x89, 0x4C, 0x24, 0x08},
};
constexpr std::size_t kShadowCasterEntryStride = 0x30;
constexpr std::size_t kShadowCasterMatrixPointerOffset = 0x08;
constexpr std::size_t kShadowCasterProxyCapacity = 4096;

constexpr std::size_t kSkinnedModelSize = 0x2130;
constexpr std::size_t kSkinnedPoseUploadFlagsOffset = 0x1FB0;
constexpr std::size_t kSkinnedPosePendingOffset = 0x1FB1;
constexpr std::size_t kSkinnedTrueJointCountOffset = 0x1FE0;
constexpr std::size_t kSkinnedPoseCpuListOffset = 0x1FF8;
constexpr std::size_t kSkinnedPosePaddedCountOffset = 0x2000;
constexpr std::size_t kSkinnedModelAssetOffset = 0x1FE8;
constexpr std::size_t kSkeletalTrackCapacity = 1024;
constexpr std::size_t kSkeletalTrackProbeLimit = 32;
constexpr std::size_t kSkeletalTrackReportCapacity = 16;
constexpr std::size_t kOwnerlessSkeletalTrackCapacity = 512;
constexpr std::size_t kOwnerlessSkeletalTrackProbeLimit = 24;
constexpr std::size_t kOwnerlessSkeletalTrackReportCapacity = 16;
constexpr std::size_t kMaximumJointCount = 256;
constexpr std::uint32_t kMaximumCinematicJointCount = 64;
constexpr double kMaximumSkeletalStateInterval = 0.050;
constexpr double kMaximumJointTranslationJump = 16.0;
constexpr double kMaximumJointRotationJumpDegrees = 90.0;

constexpr double kNativeSimulationStep = 0.008333334;
constexpr double kMaximumWorldStateInterval = 0.050;
constexpr double kMaximumWorldPositionJump = 64.0;
constexpr double kMaximumWorldRotationJumpDegrees = 90.0;
constexpr std::size_t kWorldTransformCapacity = 8192;
constexpr std::size_t kWorldTransformProbeLimit = 64;
constexpr std::uint64_t kWorldTransformStaleFrames = 600;
constexpr std::size_t kWorldTrackReportCapacity = 16;
constexpr std::size_t kNonRigidTrackCapacity = 1024;
constexpr std::size_t kNonRigidTrackProbeLimit = 32;
constexpr std::size_t kNonRigidTrackReportCapacity = 8;
constexpr std::size_t kShadowCorrectionCapacity = 4096;
constexpr std::size_t kShadowCorrectionProbeLimit = 32;
constexpr std::uint64_t kShadowCorrectionMaximumAge = 2;

constexpr std::size_t kViewOriginOffset = 0xA8;
constexpr std::size_t kViewOriginDuplicateOffset = 0xC0;
constexpr std::size_t kViewAxisOffset = 0xCC;

constexpr double kTimeEpsilon = 1.0e-7;
constexpr double kMaximumStateInterval = 0.050;
constexpr double kMaximumPositionJump = 5.0;
constexpr double kMaximumRotationJumpDegrees = 45.0;
constexpr double kMinimumAlpha = -0.25;
constexpr double kMaximumAlpha = 2.0;
constexpr double kPi = 3.14159265358979323846;

HMODULE g_pluginModule = nullptr;
std::uintptr_t g_executableBase = 0;
void* g_relay = nullptr;
std::array<void*, 2> g_shadowCasterBuildTrampolines{};
void* g_renderModelGpuCopyTrampoline = nullptr;
void* g_skinnedPoseUploadTrampoline = nullptr;
bool g_mouseLookDeltaPatched = false;
std::atomic<bool> g_enabled{true};
std::atomic<bool> g_transformInterpolationRuntimeEnabled{true};
std::atomic<bool> g_skeletalInterpolationRuntimeEnabled{true};
std::atomic<bool> g_firstPersonHandsRuntimeEnabled{true};
std::atomic<bool> g_realTimeTurnRuntimeEnabled{true};
std::atomic<bool> g_slowMotionActive{false};
std::atomic<bool> g_initializationStarted{false};
bool g_f10WasDown = false;
bool g_f11WasDown = false;
HANDLE g_telemetryMapping = nullptr;
bool g_unlockAbove120 = false;
int g_maxFps = 0;
bool g_verboseLog = false;
bool g_stabilizeMouseSensitivity = false;
bool g_stabilizeFirstPersonHands = false;
bool g_realTimeTurnPrediction = false;
bool g_interpolateWorldTransforms = false;
bool g_interpolateCinematicTransforms = false;
bool g_interpolateShadowTransforms = false;
bool g_interpolateFirstPersonSkeletons = false;
bool g_interpolateWorldSkeletons = false;
bool g_interpolateCinematicSkeletons = false;
bool g_enableAdaptiveInterpolation = false;
bool g_fullInterpolationInCutscenes = false;
bool g_fullInterpolationInSlowMotion = false;
bool g_enableTelemetry = false;
bool g_enableInterpolationAbProbe = false;
bool g_toggleSounds = true;
bool g_overlay = false;
// [Fix] PresentMode: 0 = the game's own sync interval, 1 = mailbox (windowed
// presents use sync interval 0, so the compositor shows the newest frame),
// 2 = mode 1 plus a flip-discard swap chain with 3 buffers created in place of
// the game's blt swap chain (no tearing flag), see InstallFlipSwapChainHooks.
// 3 = plugin-owned mailbox: the game, ReShade and Luma draw into a proxy back
// buffer, the game's Present copies it into a 3-frame ring and returns at
// once, and a plugin thread presents the frame best matching the refresh
// cadence, see the "PresentMode=3" section.
int g_presentMode = 0;
// [Fix] PresentThread (PresentMode=3 only): 0 keeps the proxy back buffer but
// presents on the game thread, which separates proxy problems from threading.
bool g_mailboxPresentThread = true;
// [Fix] PresentPacingHz (PresentMode=4 diagnostic): forward Presents at this
// rate instead of the display refresh; 0 = the refresh rate. A low value shows
// whether presentation is what gates the game's frame rate.
int g_presentPacingHz = 0;
// [Fix] SkippedTestPresent (PresentMode=4): 1 = for each skipped frame, call
// the real Present with DXGI_PRESENT_TEST (shows nothing) so overlays that
// count Presents, like Steam's FPS counter, count rendered frames. Read live.
bool g_skippedTestPresent = false;
// [Fix] FpsReadout (PresentMode=4): 1 = draw "rendered / shown FPS" in the
// top-right corner through the plugin overlay (needs Overlay=1). Read live.
bool g_fpsReadout = false;
std::atomic<int> g_readoutRenderedFps{0};
std::atomic<int> g_readoutShownFps{0};
// Set at process detach: the mailbox stops intercepting and its thread stops
// touching D3D while other modules are being torn down.
std::atomic<bool> g_mailboxShuttingDown{false};
PVOID g_crashLogHandle = nullptr;
bool InstallFlipSwapChainHooks();
bool MailboxGamePresent(IDXGISwapChain* swapChain, UINT flags, HRESULT* result);
// 4 = paced present on the game thread: the game renders uncapped and the
// real Present runs at most once per refresh period; frames in between skip
// it (the next frame overwrites the blt back buffer). Everything stays on the
// game thread, which Luma and overlays that hook Present require.
bool PacedPresentSkip(IDXGISwapChain* swapChain, UINT flags);
// Forwards a paced Present without blocking (DXGI_PRESENT_DO_NOT_WAIT); a
// still-busy display queue drops the frame and retries on the next one.
HRESULT PacedPresentForward(IDXGISwapChain* swapChain, UINT flags, bool present1,
                            const DXGI_PRESENT_PARAMETERS* parameters);
// Set while the overlay creates its throwaway probe swap chain.
std::atomic<bool> g_creatingProbeSwapChain{false};
extern std::atomic<int> g_screenParticleMode;
void CycleScreenParticleMode();
bool InstallInlineHook(std::uintptr_t rva, const unsigned char* expected, std::size_t length,
                       const void* hook, void** original, const char* description);
void TryInstallOverlayPresentHook();
void UpdateForcedBloodEffect();
void UpdateSlowMotionKey();
void ReleaseSlowMotionBeforeWorldFree();
void SyncFpsFixCvars();
struct Transform;
void NoteCameraOrigins(const Transform& raw, const Transform& output);
void NoteCameraCutCopyView(const void* source, const Transform& raw);
void InstallCameraCutLogHooks();
void* ReadPlayerEntity();
extern bool g_teleportLog;
bool InstallModelLifetimeHooks();
bool PurgeFreedModels();
bool ModelFreedSincePurge(const void* model);
extern bool g_cameraCutLog;
void RefreshScreenParticlesForCamera(const Transform& predicted);
void ToggleForcedBloodEffect();
void ToggleDevGui();
void NoteSimulationTime(double simulationTime);
bool RunPauseMenuDevGuiAction();
bool g_crashLog = false;
std::atomic<bool> g_forceBloodEffect{false};
// [Diagnostics] SlowMotionKey: a virtual-key code (5 = mouse X1, 6 = mouse X2)
// that toggles the power wheel's time bend without the wheel; 0 disables it.
int g_slowMotionKey = 0;
// The wheel's bendTimeInfo: its decl (ui/gamelogic/state_powerwheel) sets none,
// so the constructor defaults apply (0x4F4BF6): 5 %, no easing either way.
float g_slowMotionWorldScale = 0.05f;
float g_slowMotionUnbentScale = 0.05f;
float g_slowMotionEaseIn = 0.0f;
float g_slowMotionEaseOut = 0.0f;
int g_devGuiScale = 0;
bool g_autoContinueLoadScreen = false;
bool g_autoAbSchedule = false;
int g_autoAbSegmentSeconds = 20;
int g_autoAbRounds = 2;
bool g_autoAbQuitWhenDone = false;
bool g_sourceLevelTransforms = false;
bool g_sourceLevelWrites = false;
bool g_sourceLevelHands = false;
bool g_renderModelGpuCopyHookSkipped = false;
bool g_sourceLevelInstalled = false;
// AutoContinueLoadScreen without SourceLevelTransforms: only the render-world
// flush slot is hooked, and the hook does nothing but the load-screen check.
bool g_flushHookOnly = false;
// D2RW_GetSnapshot export for other mods (RenderWorldExport).
bool g_renderWorldExportEnabled = true;
// RenderWorldExportLog: builds the snapshot without a reader and logs its
// counts once per second (for testing the export).
bool g_renderWorldExportLog = false;
std::atomic<bool> g_sourceLevelRuntimeEnabled{true};
std::atomic<std::uint64_t> g_abSourceFlushTicks{0};
std::atomic<std::uint64_t> g_abSourceFlushOriginalTicks{0};
std::atomic<std::uint64_t> g_abSourceWrites{0};
bool SourceLevelWritesSelected();
void LogWindMaterials();
void ReadTestLoadSettings();
bool SourceHandsSelected();
void ObserveSourceLevelRendererCall();
bool g_logTimeScale = false;
std::atomic<bool> g_adaptiveInterpolationManualOverride{false};
std::atomic<int> g_unlockState{0};
// 0 = not resolved yet, 1 = engine limiter in use, 2 = unavailable.
std::atomic<int> g_frameLimiterState{0};
std::atomic<int> g_mouseStabilizationState{0};
std::atomic<int> g_firstPersonRenderState{0};
std::atomic<int> g_worldTransformRenderState{0};
std::atomic<std::uint64_t> g_worldTransformAdjustedCount{0};
std::atomic<std::uint64_t> g_worldTransformCapacityMissCount{0};
std::atomic<std::uint64_t> g_shadowMatrixCalls{0};
std::atomic<std::uint64_t> g_shadowCorrectionPublications{0};
std::atomic<std::uint64_t> g_shadowMatrixDirectMatches{0};
std::atomic<std::uint64_t> g_shadowMatrixContentMatches{0};
std::atomic<std::uint64_t> g_shadowMatrixAmbiguousMatches{0};
std::atomic<std::uint64_t> g_shadowMatrixAdjusted{0};
std::atomic<std::uint64_t> g_shadowMatrixCacheMisses{0};
std::atomic<std::uint64_t> g_shadowMatrixUnreadable{0};
std::atomic<std::uint64_t> g_shadowCorrectionPointerCapacityMisses{0};
std::atomic<std::uint64_t> g_shadowCorrectionContentCapacityMisses{0};
std::atomic<std::uint64_t> g_shadowCasterProxyCalls{0};
std::atomic<std::uint64_t> g_shadowCasterProxyLists{0};
std::atomic<std::uint64_t> g_shadowCasterProxyCapacityMisses{0};
std::atomic<int> g_worldSkeletalRenderState{0};
std::atomic<std::uint64_t> g_worldSkeletalAdjustedCount{0};
std::atomic<int> g_firstPersonSkeletalRenderState{0};
std::atomic<std::uint64_t> g_firstPersonSkeletalAdjustedCount{0};
std::atomic<std::uint64_t> g_abRenderModelHookCalls{0};
std::atomic<std::uint64_t> g_abFirstPersonRootCorrections{0};
std::atomic<std::uint64_t> g_abSkeletalHookCalls{0};
// QPC ticks spent in each hook in total and inside the original engine
// function; the difference is the plugin's own CPU cost. Probe-only.
std::atomic<std::uint64_t> g_abRenderModelHookTicks{0};
std::atomic<std::uint64_t> g_abRenderModelOriginalTicks{0};
std::atomic<std::uint64_t> g_abSkeletalHookTicks{0};
std::atomic<std::uint64_t> g_abSkeletalOriginalTicks{0};

struct WorldTransformDiagnostics {
    std::atomic<std::uint64_t> candidates{0};
    std::atomic<std::uint64_t> exactStaticType{0};
    std::atomic<std::uint64_t> exactSkinnedType{0};
    std::atomic<std::uint64_t> eligible{0};
    std::atomic<std::uint64_t> rigid{0};
    std::atomic<std::uint64_t> uniformScaled{0};
    std::atomic<std::uint64_t> reflectedRigid{0};
    std::atomic<std::uint64_t> reflectedMoving{0};
    std::atomic<std::uint64_t> reflectedAdjusted{0};
    std::atomic<std::uint64_t> cinematicEligible{0};
    std::atomic<std::uint64_t> cinematicAdjusted{0};
    std::atomic<std::uint64_t> slowMotionCharacters{0};
    std::atomic<std::uint64_t> moving{0};
    std::atomic<std::uint64_t> tracksCreated{0};
    std::atomic<std::uint64_t> samplePairs{0};
    std::atomic<std::uint64_t> vtableRejected{0};
    std::atomic<std::uint64_t> depthHackRejected{0};
    std::atomic<std::uint64_t> ownerRejected{0};
    std::atomic<std::uint64_t> nonRigidRejected{0};
    std::atomic<std::uint64_t> currentNonRigidRejected{0};
    std::atomic<std::uint64_t> previousNonRigidRejected{0};
    std::atomic<std::uint64_t> discontinuityRejected{0};
    std::atomic<std::uint64_t> sameTimeMutationRejected{0};
    std::atomic<std::uint64_t> jumpRejected{0};
    std::atomic<std::uint64_t> reflectionParityRejected{0};
    std::atomic<std::uint64_t> skinnedAdjusted{0};
};

struct ObservedWorldVtable {
    std::atomic<std::uintptr_t> rva{0};
    std::atomic<std::uint64_t> count{0};
};

WorldTransformDiagnostics g_worldDiagnostics;
std::array<ObservedWorldVtable, 8> g_observedWorldVtables{};
std::atomic<std::uint64_t> g_nextWorldDiagnosticsSerial{600};

struct SharedTelemetry {
    volatile LONG64 sequence;
    std::uint32_t version;
    std::uint32_t size;
    std::uint32_t enabled;
    std::uint32_t applied;
    double scaledTime;
    double simulationTime;
    double alpha;
    float rawOrigin[3];
    float outputOrigin[3];
    float rawAxis[9];
    float outputAxis[9];
};

static_assert(sizeof(SharedTelemetry) == 144, "Unexpected telemetry layout");
SharedTelemetry* g_telemetry = nullptr;
double g_lastAlpha = std::numeric_limits<double>::quiet_NaN();

using CopyViewFn = void*(__fastcall*)(void*, const void*);
CopyViewFn g_originalCopyView = nullptr;

using RenderModelGpuCopyFn = void(__fastcall*)(void*, void*, float, void*);
RenderModelGpuCopyFn g_originalRenderModelGpuCopy = nullptr;

using ShadowCasterBuildFnA = unsigned char(__fastcall*)(
    void*, void*, std::uint64_t*, float*, void*, float);
using ShadowCasterBuildFnB = unsigned char(__fastcall*)(
    void*, void*, std::uint64_t*, float*, void*, float, std::uint32_t, void*);
ShadowCasterBuildFnA g_originalShadowCasterBuildA = nullptr;
ShadowCasterBuildFnB g_originalShadowCasterBuildB = nullptr;

using SkinnedPoseUploadFn = std::uint64_t(__fastcall*)(void*, void*);
SkinnedPoseUploadFn g_originalSkinnedPoseUpload = nullptr;

struct Vec3 {
    double x;
    double y;
    double z;
};

struct Quaternion {
    double w;
    double x;
    double y;
    double z;
};

struct Transform {
    Vec3 origin;
    float axis[9];
};

struct PredictionState {
    bool initialized = false;
    const void* sourceView = nullptr;
    double previousTime = 0.0;
    double currentTime = 0.0;
    // Scaled time of the frames that produced each sample.
    double previousCaptureTime = 0.0;
    double currentCaptureTime = 0.0;
    Transform previous{};
    Transform current{};
};

PredictionState g_prediction;

struct Matrix4 {
    float values[16]{};
};

struct ShadowCasterProxyStorage {
    alignas(16) std::array<unsigned char,
        kShadowCasterProxyCapacity * kShadowCasterEntryStride> entries{};
    alignas(16) std::array<Matrix4, kShadowCasterProxyCapacity> matrices{};
    std::array<unsigned char, kShadowCasterProxyCapacity> corrected{};
    bool active = false;
};

thread_local ShadowCasterProxyStorage g_shadowCasterProxyStorage;

struct RenderCorrectionState {
    Matrix4 currentDelta{};
    Matrix4 currentInverseDelta{};
    Matrix4 previousDelta{};
    Matrix4 previousInverseDelta{};
    // This frame's raw and presented camera matrices.
    Matrix4 currentRawCamera{};
    Matrix4 currentOutputCamera{};
    bool currentValid = false;
    bool previousValid = false;
    std::uint64_t serial = 0;
};

SRWLOCK g_renderCorrectionLock = SRWLOCK_INIT;
RenderCorrectionState g_renderCorrection;

struct PresentationContext {
    double scaledTime = 0.0;
    double simulationTime = 0.0;
    // Stretches the sample-interval limits while slow motion lengthens ticks.
    double intervalScale = 1.0;
    // Slow motion only: how far presentation trails scaledTime, so the
    // presented time never passes the newest tick (see UpdatePresentDelay).
    double presentDelay = 0.0;
    std::uint64_t serial = 0;
    bool valid = false;
};

// The newest tick's time leads or trails scaledTime depending on how the frame
// rounds its tick count (by up to half a tick either way when it rounds to
// nearest, up to a whole tick behind when it floors). Presenting at
// scaledTime - (the largest lead seen over the last eight ticks) stays inside
// the newest pair at every frame, whichever rounding the game uses; eight
// ticks cover the frame/tick beat when a tick spans only one or two frames.
struct PresentDelayState {
    static constexpr int kTicks = 8;
    bool active = false;
    double tickTime = 0.0;
    int newest = 0;
    double leads[kTicks]{};
};
PresentDelayState g_presentDelayState;

SRWLOCK g_presentationContextLock = SRWLOCK_INIT;
PresentationContext g_presentationContext;
std::atomic<std::uint64_t> g_presentationSerial{0};

void PublishPresentationContext();
bool ReadPresentationContext(PresentationContext& context);
double SampleIntervalScale();
bool PresentBehindActive(double intervalScale);
double PresentBehindAlpha(double presentTime, double previousTime, double currentTime);
void UpdatePresentDelay(PresentDelayState& state, PresentationContext& context);
void NoteSlowMotionHandsOutput(const void* model, const void* palette, std::uint32_t joints,
                               double alpha);
bool RuntimeTransformInterpolationEnabled();
bool RuntimeSkeletalInterpolationEnabled();
bool RuntimeFirstPersonHandsEnabled();

struct WorldTransformTrack {
    const void* renderModel = nullptr;
    const void* owner = nullptr;
    const void* modelAsset = nullptr;
    std::uintptr_t vtable = 0;
    double previousTime = 0.0;
    double currentTime = 0.0;
    Matrix4 previous{};
    Matrix4 current{};
    Matrix4 previousPresented{};
    Matrix4 lastPresented{};
    std::uint64_t lastSeenSerial = 0;
    std::uint64_t lastPresentedSerial = 0;
    std::uint64_t diagnosticId = 0;
    std::uint64_t firstSeenSerial = 0;
    std::uint64_t firstMotionSerial = 0;
    std::uint64_t lastMotionSerial = 0;
    std::uint64_t lastCorrectionSerial = 0;
    std::uint64_t motionSamples = 0;
    std::uint64_t correctionBuilds = 0;
    std::uint64_t reportedMotionSamples = 0;
    std::uint64_t reportedCorrectionBuilds = 0;
    std::uint64_t discontinuities = 0;
    std::uint64_t currentMatrixHash = 0;
    bool hasPair = false;
    bool hasLastPresented = false;
    bool reflected = false;
};

struct NonRigidWorldTrack {
    const void* renderModel = nullptr;
    const void* owner = nullptr;
    double simulationTime = 0.0;
    Matrix4 current{};
    std::uint64_t diagnosticId = 0;
    std::uint64_t firstSeenSerial = 0;
    std::uint64_t lastSeenSerial = 0;
    std::uint64_t firstChangeSerial = 0;
    std::uint64_t lastChangeSerial = 0;
    std::uint64_t changes = 0;
    std::uint64_t reportedChanges = 0;
    bool currentRigid = false;
    bool previousRigid = false;
};

SRWLOCK g_worldTransformLock = SRWLOCK_INIT;
std::array<WorldTransformTrack, kWorldTransformCapacity> g_worldTransforms{};
std::atomic<std::uint64_t> g_nextWorldTrackId{1};
std::array<NonRigidWorldTrack, kNonRigidTrackCapacity> g_nonRigidWorldTracks{};
std::atomic<std::uint64_t> g_nextNonRigidTrackId{1};
std::atomic<std::uint64_t> g_nonRigidTrackCapacityMissCount{0};

struct ShadowCorrectionEntry {
    const void* matrix = nullptr;
    std::uint64_t matrixHash = 0;
    Matrix4 currentDelta{};
    std::uint64_t presentationSerial = 0;
};

SRWLOCK g_shadowCorrectionLock = SRWLOCK_INIT;
std::array<ShadowCorrectionEntry, kShadowCorrectionCapacity>
    g_shadowCorrectionsByPointer{};
std::array<ShadowCorrectionEntry, kShadowCorrectionCapacity>
    g_shadowCorrectionsByContent{};

struct SkeletalDiagnostics {
    std::atomic<std::uint64_t> calls{0};
    std::atomic<std::uint64_t> exactSkinnedType{0};
    std::atomic<std::uint64_t> worldEligible{0};
    std::atomic<std::uint64_t> firstPersonEligible{0};
    std::atomic<std::uint64_t> cinematicEligible{0};
    std::atomic<std::uint64_t> slowMotionCharacters{0};
    std::atomic<std::uint64_t> firstPersonDisabled{0};
    std::atomic<std::uint64_t> depthHackRejected{0};
    std::atomic<std::uint64_t> ownerRejected{0};
    std::atomic<std::uint64_t> firstPersonOwnerFallback{0};
    std::atomic<std::uint64_t> layoutRejected{0};
    std::atomic<std::uint64_t> pendingSamples{0};
    std::atomic<std::uint64_t> timeSamples{0};
    std::atomic<std::uint64_t> changedSamples{0};
    std::atomic<std::uint64_t> rigidPalettes{0};
    std::atomic<std::uint64_t> nonRigidPalettes{0};
    std::atomic<std::uint64_t> sameTimeChanges{0};
    std::atomic<std::uint64_t> tracksCreated{0};
    std::atomic<std::uint64_t> samplePairs{0};
    std::atomic<std::uint64_t> worldSamplePairs{0};
    std::atomic<std::uint64_t> firstPersonSamplePairs{0};
    std::atomic<std::uint64_t> cinematicSamplePairs{0};
    std::atomic<std::uint64_t> preparedUploads{0};
    std::atomic<std::uint64_t> worldPreparedUploads{0};
    std::atomic<std::uint64_t> firstPersonPreparedUploads{0};
    std::atomic<std::uint64_t> cinematicPreparedUploads{0};
    std::atomic<std::uint64_t> adjustedUploads{0};
    std::atomic<std::uint64_t> worldAdjustedUploads{0};
    std::atomic<std::uint64_t> firstPersonAdjustedUploads{0};
    std::atomic<std::uint64_t> cinematicAdjustedUploads{0};
    std::atomic<std::uint64_t> forcedUploads{0};
    std::atomic<std::uint64_t> worldForcedUploads{0};
    std::atomic<std::uint64_t> firstPersonForcedUploads{0};
    std::atomic<std::uint64_t> cinematicForcedUploads{0};
    std::atomic<std::uint64_t> forcedUploadFailures{0};
    std::atomic<std::uint64_t> preparedWithoutUpload{0};
    std::atomic<std::uint64_t> adjustedFrames{0};
    std::atomic<std::uint64_t> firstPersonAdjustedFrames{0};
    std::atomic<std::uint64_t> cinematicAdjustedFrames{0};
    std::atomic<std::uint64_t> sameFrameUploads{0};
    std::atomic<std::uint64_t> changedOutputs{0};
    std::atomic<std::uint64_t> repeatedOutputs{0};
    std::atomic<std::uint64_t> uploadGapOne{0};
    std::atomic<std::uint64_t> uploadGapTwo{0};
    std::atomic<std::uint64_t> uploadGapMore{0};
    std::atomic<std::uint64_t> firstPersonChangedOutputs{0};
    std::atomic<std::uint64_t> firstPersonRepeatedOutputs{0};
    std::atomic<std::uint64_t> firstPersonUploadGapOne{0};
    std::atomic<std::uint64_t> firstPersonUploadGapTwo{0};
    std::atomic<std::uint64_t> firstPersonUploadGapMore{0};
    std::array<std::atomic<std::uint64_t>, 5> alphaBuckets{};
    std::atomic<std::uint64_t> discontinuityRejected{0};
    std::atomic<std::uint64_t> interpolationRejected{0};
};

struct SkeletalObservationTrack {
    const void* renderModel = nullptr;
    const void* owner = nullptr;
    const void* modelAsset = nullptr;
    const void* cpuPalette = nullptr;
    std::uint32_t jointCount = 0;
    std::uint32_t paddedJointCount = 0;
    double previousTime = 0.0;
    double simulationTime = 0.0;
    std::uint64_t checksum = 0;
    std::uint64_t diagnosticId = 0;
    std::uint64_t firstSeenSerial = 0;
    std::uint64_t lastSeenSerial = 0;
    std::uint64_t firstChangeSerial = 0;
    std::uint64_t lastChangeSerial = 0;
    std::uint64_t samples = 0;
    std::uint64_t changes = 0;
    std::uint64_t rigidSamples = 0;
    std::uint64_t interpolationBuilds = 0;
    std::uint64_t reportedSamples = 0;
    std::uint64_t reportedChanges = 0;
    std::uint64_t reportedInterpolationBuilds = 0;
    float rootTranslation[3]{};
    std::uint32_t firstNonRigidJoint =
        std::numeric_limits<std::uint32_t>::max();
    double nonRigidRowLength[3]{};
    double nonRigidMaximumRowDot = 0.0;
    double nonRigidDeterminant = 0.0;
    bool lastPaletteRigid = false;
    bool firstPerson = false;
    bool cinematic = false;
    bool hasSnapshot = false;
    bool hasPair = false;
    bool hasPresentedOutput = false;
    std::uint64_t lastPresentedSerial = 0;
    std::uint64_t lastPresentedChecksum = 0;
    std::array<d2_pose::JointMatrix, kMaximumJointCount> previousPalette{};
    std::array<d2_pose::JointMatrix, kMaximumJointCount> currentPalette{};
    std::uint64_t teleportSince = 0;  // TeleportLog: last teleport serial checked
};

struct OwnerlessSkeletalTrack {
    const void* renderModel = nullptr;
    const void* modelAsset = nullptr;
    const void* cpuPalette = nullptr;
    double simulationTime = 0.0;
    std::uint64_t checksum = 0;
    std::uint64_t diagnosticId = 0;
    std::uint64_t firstSeenSerial = 0;
    std::uint64_t lastSeenSerial = 0;
    std::uint64_t firstChangeSerial = 0;
    std::uint64_t lastChangeSerial = 0;
    std::uint64_t samples = 0;
    std::uint64_t changes = 0;
    std::uint64_t rigidSamples = 0;
    std::uint64_t reportedSamples = 0;
    std::uint64_t reportedChanges = 0;
    std::uint32_t jointCount = 0;
    std::uint32_t paddedJointCount = 0;
    std::uint32_t firstNonRigidJoint =
        std::numeric_limits<std::uint32_t>::max();
    float rootTranslation[3]{};
    signed char pending = 0;
    bool lastPaletteRigid = false;
};

SkeletalDiagnostics g_skeletalDiagnostics;
SRWLOCK g_skeletalObservationLock = SRWLOCK_INIT;
std::atomic<std::uint64_t> g_skeletalLockContended{0};

// Pose uploads run on several renderer worker threads; count how often the
// shared observation lock is already held.
void AcquireSkeletalObservationLock() {
    if (!TryAcquireSRWLockExclusive(&g_skeletalObservationLock)) {
        g_skeletalLockContended.fetch_add(1, std::memory_order_relaxed);
        AcquireSRWLockExclusive(&g_skeletalObservationLock);
    }
}
std::array<SkeletalObservationTrack, kSkeletalTrackCapacity>
    g_skeletalObservationTracks{};
std::array<OwnerlessSkeletalTrack, kOwnerlessSkeletalTrackCapacity>
    g_ownerlessSkeletalTracks{};
std::atomic<std::uint64_t> g_nextSkeletalTrackId{1};
std::atomic<std::uint64_t> g_skeletalTrackCapacityMissCount{0};
std::atomic<std::uint64_t> g_ownerlessSkeletalTrackCapacityMissCount{0};
std::atomic<std::uint64_t> g_nextSkeletalDiagnosticsSerial{600};

struct SkeletalPreparedUpload {
    const void* renderModel = nullptr;
    const void* owner = nullptr;
    std::uint64_t diagnosticId = 0;
    std::uint64_t presentationSerial = 0;
    std::uint64_t outputChecksum = 0;
    double alpha = 0.0;
    bool firstPerson = false;
    bool cinematic = false;
};

constexpr double kAbProbeWarmupSeconds = 2.0;
constexpr double kAbProbeHistogramBinMilliseconds = 0.25;
constexpr std::size_t kAbProbeHistogramBinCount = 401;

struct InterpolationAbCounterSnapshot {
    std::uint64_t renderModelHookCalls = 0;
    std::uint64_t firstPersonRootCorrections = 0;
    std::uint64_t worldCandidates = 0;
    std::uint64_t worldAdjustments = 0;
    std::uint64_t skeletalHookCalls = 0;
    std::uint64_t skeletalPrepareCalls = 0;
    std::uint64_t skeletalAdjustments = 0;
    std::uint64_t forcedUploads = 0;
    std::uint64_t renderModelHookTicks = 0;
    std::uint64_t renderModelOriginalTicks = 0;
    std::uint64_t skeletalHookTicks = 0;
    std::uint64_t skeletalOriginalTicks = 0;
    std::uint64_t sourceFlushTicks = 0;
    std::uint64_t sourceFlushOriginalTicks = 0;
    std::uint64_t sourceWrites = 0;
};

struct InterpolationAbProbeState {
    bool capturing = false;
    bool hasPreviousFrame = false;
    bool samplingStarted = false;
    bool transformInterpolationEnabled = true;
    bool skeletalInterpolationEnabled = true;
    bool firstPersonHandsEnabled = true;
    bool sourceLevelTransforms = false;
    std::uint64_t segmentId = 0;
    std::uint64_t startPresentationSerial = 0;
    std::uint64_t sampleStartPresentationSerial = 0;
    std::uint64_t lastPresentationSerial = 0;
    LARGE_INTEGER frequency{};
    LARGE_INTEGER segmentStartCounter{};
    LARGE_INTEGER previousFrameCounter{};
    double previousScaledTime = 0.0;
    double previousSimulationTime = 0.0;
    std::uint64_t warmupFrames = 0;
    std::uint64_t sampledFrames = 0;
    std::uint64_t cadenceFrames = 0;
    std::uint64_t zeroTickFrames = 0;
    std::uint64_t oneTickFrames = 0;
    std::uint64_t multipleTickFrames = 0;
    std::uint64_t invalidCadenceFrames = 0;
    double sampledSeconds = 0.0;
    double simulationTicks = 0.0;
    double minimumFrameMilliseconds = std::numeric_limits<double>::infinity();
    double maximumFrameMilliseconds = 0.0;
    std::array<std::uint64_t, kAbProbeHistogramBinCount> histogram{};
    InterpolationAbCounterSnapshot countersAtStart{};
};

InterpolationAbProbeState g_interpolationAbProbe;
std::uint64_t g_nextInterpolationAbSegmentId = 1;

enum class AdaptiveInterpolationMode {
    All,
    TransformsOnly,
    Off,
};

constexpr double kAdaptiveWindowSimulationTicks = 180.0;
constexpr double kAdaptiveAllMinimumFps = 130.0;
constexpr double kAdaptiveTransformsMinimumFps = 125.0;
constexpr double kAdaptiveAllRecoveryFps = 150.0;
constexpr double kAdaptiveTransformsRecoveryFps = 135.0;
constexpr double kAdaptiveAllCostRefreshMinimumFps = 200.0;
constexpr double kAdaptiveTransformCostRefreshMinimumFps = 180.0;
constexpr double kAdaptiveCostRefreshFrameTimeRatio = 0.75;
constexpr std::uint32_t kAdaptiveRecoveryWindowCount = 2;

struct AdaptiveInterpolationGateState {
    AdaptiveInterpolationMode mode = AdaptiveInterpolationMode::All;
    bool initialized = false;
    bool learnSkeletalPenalty = false;
    bool learnTransformPenalty = false;
    double previousScaledTime = 0.0;
    double previousSimulationTime = 0.0;
    double windowFrames = 0.0;
    double windowSimulationTicks = 0.0;
    double lastAllFrameSeconds = 0.0;
    double lastTransformFrameSeconds = 0.0;
    double skeletalPenaltySeconds = 0.0;
    double transformPenaltySeconds = 0.0;
    double skeletalPenaltyReferenceFrameSeconds = 0.0;
    double transformPenaltyReferenceFrameSeconds = 0.0;
    bool hasSkeletalPenalty = false;
    bool hasTransformPenalty = false;
    std::uint32_t recoveryWindows = 0;
    bool cutsceneOverride = false;
    bool cutsceneDetectionFailed = false;
    bool slowMotionOverride = false;
    std::int32_t lastGameLogicState = -1;
};

AdaptiveInterpolationGateState g_adaptiveInterpolationGate;

void BuildSiblingPath(wchar_t* output, std::size_t capacity, const wchar_t* filename) {
    output[0] = L'\0';
    GetModuleFileNameW(g_pluginModule, output, static_cast<DWORD>(capacity));
    wchar_t* slash = wcsrchr(output, L'\\');
    if (slash != nullptr) {
        slash[1] = L'\0';
    }
    wcscat_s(output, capacity, filename);
}

void Log(const char* format, ...) {
    char message[1024]{};
    va_list arguments;
    va_start(arguments, format);
    vsnprintf_s(message, sizeof(message), _TRUNCATE, format, arguments);
    va_end(arguments);

    OutputDebugStringA(message);
    OutputDebugStringA("\n");

    wchar_t path[MAX_PATH]{};
    BuildSiblingPath(path, MAX_PATH, L"d2-high-fps-fix.log");
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(file, message, static_cast<DWORD>(strlen(message)), &written, nullptr);
        static constexpr char newline[] = "\r\n";
        WriteFile(file, newline, 2, &written, nullptr);
        CloseHandle(file);
    }
}

// Repeating measurements and counters; only with VerboseLog=1.
template <typename... Arguments>
void LogVerbose(const char* format, Arguments... arguments) {
    if (g_verboseLog) {
        Log(format, arguments...);
    }
}

// Keeps one previous log instead of letting it grow without limit.
void RollLogIfLarge() {
    constexpr LONGLONG kMaximumLogBytes = 8 * 1024 * 1024;
    wchar_t path[MAX_PATH]{};
    BuildSiblingPath(path, MAX_PATH, L"d2-high-fps-fix.log");
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &data)) {
        return;
    }
    const LONGLONG size = (static_cast<LONGLONG>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    if (size > kMaximumLogBytes) {
        wchar_t old[MAX_PATH]{};
        BuildSiblingPath(old, MAX_PATH, L"d2-high-fps-fix.old.log");
        MoveFileExW(path, old, MOVEFILE_REPLACE_EXISTING);
    }
}

// Luma's frame generation as its ReShade.ini asks for it (it may still fail to start).
bool LumaFrameGenerationConfigured() {
    wchar_t path[MAX_PATH]{};
    BuildSiblingPath(path, MAX_PATH, L"Luma-Dishonored 2.addon");
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    BuildSiblingPath(path, MAX_PATH, L"ReShade.ini");
    return GetPrivateProfileIntW(L"Luma", L"FrameGenBridge", 0, path) != 0 &&
           GetPrivateProfileIntW(L"Luma", L"FrameGenDLSSG", 0, path) != 0;
}

int PrimaryDisplayRefreshRate() {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    return EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode)
               ? static_cast<int>(mode.dmDisplayFrequency) : 0;
}

void LoadConfiguration() {
    wchar_t path[MAX_PATH]{};
    BuildSiblingPath(path, MAX_PATH, L"d2-high-fps-fix.ini");
    g_unlockAbove120 = GetPrivateProfileIntW(
        L"Fix", L"UnlockAbove120", 0, path) != 0;
    g_maxFps = static_cast<int>(GetPrivateProfileIntW(
        L"Fix", L"MaxFPS", 0, path));
    g_verboseLog = GetPrivateProfileIntW(
        L"Diagnostics", L"VerboseLog", 0, path) != 0;
    if (g_maxFps == -1) {
        const int refresh = PrimaryDisplayRefreshRate();
        const bool frameGeneration = LumaFrameGenerationConfigured();
        g_maxFps = ResolveAutoFrameCap(refresh, frameGeneration,
                                       kMinimumMaxFps, kMaximumMaxFps);
        Log("MaxFPS=-1: %d Hz screen, frame generation %s, cap %d (0 = none).",
            refresh, frameGeneration ? "configured" : "off", g_maxFps);
    } else if (g_maxFps < 0) {
        g_maxFps = 0;
    } else if (g_maxFps > 0) {
        g_maxFps = std::max(kMinimumMaxFps, std::min(kMaximumMaxFps, g_maxFps));
    }
    g_stabilizeMouseSensitivity = GetPrivateProfileIntW(
        L"Fix", L"StabilizeMouseSensitivity", 1, path) != 0;
    g_stabilizeFirstPersonHands = GetPrivateProfileIntW(
        L"Fix", L"StabilizeFirstPersonHands", 0, path) != 0;
    g_realTimeTurnPrediction = GetPrivateProfileIntW(
        L"Fix", L"RealTimeTurnPrediction", 1, path) != 0;
    g_interpolateWorldTransforms = GetPrivateProfileIntW(
        L"Interpolation", L"WorldTransforms", 0, path) != 0;
    g_interpolateCinematicTransforms = GetPrivateProfileIntW(
        L"Interpolation", L"CinematicTransforms", 0, path) != 0;
    g_interpolateShadowTransforms = GetPrivateProfileIntW(
        L"Interpolation", L"ShadowTransforms", 0, path) != 0;
    g_interpolateFirstPersonSkeletons = GetPrivateProfileIntW(
        L"Interpolation", L"FirstPersonSkeletons", 0, path) != 0;
    g_interpolateWorldSkeletons = GetPrivateProfileIntW(
        L"Interpolation", L"WorldSkeletons", 0, path) != 0;
    g_interpolateCinematicSkeletons = GetPrivateProfileIntW(
        L"Interpolation", L"CinematicSkeletons", 0, path) != 0;
    g_enableAdaptiveInterpolation = GetPrivateProfileIntW(
        L"Interpolation", L"AdaptivePerformanceGate", 0, path) != 0;
    g_sourceLevelTransforms = GetPrivateProfileIntW(
        L"Interpolation", L"SourceLevelTransforms", 1, path) != 0;
    g_sourceLevelWrites = g_sourceLevelTransforms &&
        GetPrivateProfileIntW(L"Interpolation", L"SourceLevelWrites", 1, path) != 0;
    g_renderWorldExportEnabled = GetPrivateProfileIntW(
        L"Interpolation", L"RenderWorldExport", 1, path) != 0;
    g_cameraCutLog = GetPrivateProfileIntW(L"Diagnostics", L"CameraCutLog", 0, path) != 0;
    g_teleportLog = GetPrivateProfileIntW(L"Diagnostics", L"TeleportLog", 0, path) != 0;
    ReadTestLoadSettings();
    g_renderWorldExportLog = g_renderWorldExportEnabled && GetPrivateProfileIntW(
        L"Interpolation", L"RenderWorldExportLog", 0, path) != 0;
    g_sourceLevelHands = g_sourceLevelWrites &&
        GetPrivateProfileIntW(L"Interpolation", L"SourceLevelHands", 1, path) != 0;
    g_screenParticleMode.store(g_sourceLevelHands
        ? std::max(0, std::min(3, static_cast<int>(GetPrivateProfileIntW(
              L"Interpolation", L"ScreenParticleCorrection", 3, path))))
        : 0, std::memory_order_relaxed);
    g_fullInterpolationInCutscenes = GetPrivateProfileIntW(
        L"Interpolation", L"FullInterpolationInCutscenes", 1, path) != 0;
    g_fullInterpolationInSlowMotion = GetPrivateProfileIntW(
        L"Interpolation", L"FullInterpolationInSlowMotion", 1, path) != 0;
    g_enableTelemetry = GetPrivateProfileIntW(
        L"Diagnostics", L"Telemetry", 0, path) != 0;
    g_enableInterpolationAbProbe = GetPrivateProfileIntW(
        L"Diagnostics", L"InterpolationABProbe", 0, path) != 0;
    g_toggleSounds = GetPrivateProfileIntW(
        L"Diagnostics", L"ToggleSounds", 1, path) != 0;
    g_overlay = GetPrivateProfileIntW(
        L"Diagnostics", L"Overlay", 0, path) != 0;
    g_presentMode = std::max(0, std::min(4, static_cast<int>(
        GetPrivateProfileIntW(L"Fix", L"PresentMode", 0, path))));
    g_mailboxPresentThread =
        GetPrivateProfileIntW(L"Fix", L"PresentThread", 1, path) != 0;
    g_presentPacingHz = std::max(0, std::min(1000, static_cast<int>(
        GetPrivateProfileIntW(L"Fix", L"PresentPacingHz", 0, path))));
    g_crashLog = GetPrivateProfileIntW(
        L"Diagnostics", L"CrashLog", 0, path) != 0;
    g_devGuiScale = std::max(0, std::min(4, static_cast<int>(
        GetPrivateProfileIntW(L"Diagnostics", L"DevGuiScale", 0, path))));
    g_forceBloodEffect.store(GetPrivateProfileIntW(
        L"Diagnostics", L"ForceBloodEffect", 0, path) != 0, std::memory_order_relaxed);
    g_slowMotionKey = static_cast<int>(
        GetPrivateProfileIntW(L"Diagnostics", L"SlowMotionKey", 0, path)) & 0xFF;
    {
        const auto readFloat = [&](const wchar_t* key, float fallback) {
            wchar_t text[32]{};
            GetPrivateProfileStringW(L"Diagnostics", key, L"", text, 32, path);
            wchar_t* end = nullptr;
            const double value = wcstod(text, &end);
            return end != text && std::isfinite(value) ? static_cast<float>(value) : fallback;
        };
        g_slowMotionWorldScale =
            static_cast<float>(d2_pose::Clamp(readFloat(L"SlowMotionWorldScale", g_slowMotionWorldScale), 0.01, 1.0));
        g_slowMotionUnbentScale =
            static_cast<float>(d2_pose::Clamp(readFloat(L"SlowMotionUnbentScale", g_slowMotionUnbentScale), 0.01, 1.0));
        g_slowMotionEaseIn = static_cast<float>(d2_pose::Clamp(readFloat(L"SlowMotionEaseIn", g_slowMotionEaseIn), 0.0, 5.0));
        g_slowMotionEaseOut =
            static_cast<float>(d2_pose::Clamp(readFloat(L"SlowMotionEaseOut", g_slowMotionEaseOut), 0.0, 5.0));
    }
    g_autoContinueLoadScreen = GetPrivateProfileIntW(
        L"Diagnostics", L"AutoContinueLoadScreen", 0, path) != 0;
    if (g_autoContinueLoadScreen && !g_sourceLevelTransforms) {
        g_sourceLevelTransforms = true;
        g_flushHookOnly = true;
    }
    g_autoAbSchedule = GetPrivateProfileIntW(
        L"Diagnostics", L"AutoABSchedule", 0, path) != 0;
    g_autoAbSegmentSeconds = std::max(5, std::min(120, static_cast<int>(
        GetPrivateProfileIntW(L"Diagnostics", L"AutoABSegmentSeconds", 20, path))));
    g_autoAbRounds = std::max(1, std::min(10, static_cast<int>(
        GetPrivateProfileIntW(L"Diagnostics", L"AutoABRounds", 2, path))));
    g_autoAbQuitWhenDone = GetPrivateProfileIntW(
        L"Diagnostics", L"AutoABQuitWhenDone", 0, path) != 0;
    if (g_autoAbSchedule) {
        Log("Configuration: AutoABSchedule=1, AutoABSegmentSeconds=%d, "
            "AutoABRounds=%d, AutoABQuitWhenDone=%u.", g_autoAbSegmentSeconds,
            g_autoAbRounds, g_autoAbQuitWhenDone ? 1U : 0U);
    }
    g_logTimeScale = GetPrivateProfileIntW(
        L"Diagnostics", L"TimeScaleLog", 1, path) != 0;
    Log("Configuration: UnlockAbove120=%u, MaxFPS=%d, StabilizeMouseSensitivity=%u, "
        "StabilizeFirstPersonHands=%u, RealTimeTurnPrediction=%u, "
        "WorldTransforms=%u, CinematicTransforms=%u, ShadowTransforms=%u, "
        "FirstPersonSkeletons=%u, WorldSkeletons=%u, "
        "CinematicSkeletons=%u, AdaptivePerformanceGate=%u, "
        "FullInterpolationInCutscenes=%u, FullInterpolationInSlowMotion=%u, "
        "Telemetry=%u, InterpolationABProbe=%u, TimeScaleLog=%u.",
        g_unlockAbove120 ? 1U : 0U, g_maxFps,
        g_stabilizeMouseSensitivity ? 1U : 0U,
        g_stabilizeFirstPersonHands ? 1U : 0U,
        g_realTimeTurnPrediction ? 1U : 0U,
        g_interpolateWorldTransforms ? 1U : 0U,
        g_interpolateCinematicTransforms ? 1U : 0U,
        g_interpolateShadowTransforms ? 1U : 0U,
        g_interpolateFirstPersonSkeletons ? 1U : 0U,
        g_interpolateWorldSkeletons ? 1U : 0U,
        g_interpolateCinematicSkeletons ? 1U : 0U,
        g_enableAdaptiveInterpolation ? 1U : 0U,
        g_fullInterpolationInCutscenes ? 1U : 0U,
        g_fullInterpolationInSlowMotion ? 1U : 0U,
        g_enableTelemetry ? 1U : 0U,
        g_enableInterpolationAbProbe ? 1U : 0U,
        g_logTimeScale ? 1U : 0U);
    Log("Configuration: SourceLevelTransforms=%u, SourceLevelWrites=%u, "
        "SourceLevelHands=%u, ToggleSounds=%u, Overlay=%u, "
        "AutoContinueLoadScreen=%u.",
        g_sourceLevelTransforms ? 1U : 0U, g_sourceLevelWrites ? 1U : 0U,
        g_sourceLevelHands ? 1U : 0U, g_toggleSounds ? 1U : 0U,
        g_overlay ? 1U : 0U, g_autoContinueLoadScreen ? 1U : 0U);
    if (g_realTimeTurnPrediction) {
        Log("In ordinary play, camera rotation follows the real time between "
            "game frames, as mouse look does; Ctrl+Shift+F10 switches to the "
            "simulation-time rotation rule for comparison.");
    }
    if (g_enableInterpolationAbProbe) {
        Log("A/B controls: Ctrl+F11 starts/stops a clean measurement segment; "
            "F11 toggles all configured interpolation; Alt+F11 cycles all, "
            "transforms-only, skeletons-only, and off; Shift+F11 toggles only "
            "first-person root stabilization. Camera prediction, mouse "
            "stabilization, and the FPS unlock remain unchanged.");
        if (g_sourceLevelWrites) {
            Log("A/B control: Ctrl+Shift+F11 switches world transforms between "
                "the source-level (render-world flush) and per-draw methods.");
        }
        if (g_enableAdaptiveInterpolation) {
            Log("Adaptive interpolation is suspended while "
                "InterpolationABProbe=1 so benchmark profiles remain fixed.");
        }
    } else if (g_enableAdaptiveInterpolation) {
        Log("Adaptive interpolation gate enabled: skeletal interpolation is "
            "shed before transform interpolation, with cadence hysteresis and "
            "measured-cost recovery.");
        if (g_fullInterpolationInCutscenes) {
            Log("Cutscenes keep every configured interpolation layer enabled "
                "and are excluded from adaptive cadence measurement.");
        }
        if (g_fullInterpolationInSlowMotion) {
            Log("Slow motion keeps every configured interpolation layer "
                "enabled and is excluded from adaptive cadence measurement.");
        }
    }
}

bool ComputeFileSha256(const wchar_t* path, unsigned char output[32]) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD objectLength = 0;
    DWORD hashLength = 0;
    DWORD resultLength = 0;
    std::vector<unsigned char> hashObject;
    bool success = false;

    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
        BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                          reinterpret_cast<PUCHAR>(&objectLength), sizeof(objectLength),
                          &resultLength, 0) < 0 ||
        BCryptGetProperty(algorithm, BCRYPT_HASH_LENGTH,
                          reinterpret_cast<PUCHAR>(&hashLength), sizeof(hashLength),
                          &resultLength, 0) < 0 ||
        hashLength != 32) {
        goto cleanup;
    }

    hashObject.resize(objectLength);
    if (BCryptCreateHash(algorithm, &hash, hashObject.data(), objectLength,
                         nullptr, 0, 0) < 0) {
        goto cleanup;
    }

    {
        std::vector<unsigned char> buffer(1024 * 1024);
        for (;;) {
            DWORD bytesRead = 0;
            if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, nullptr)) {
                goto cleanup;
            }
            if (bytesRead == 0) {
                break;
            }
            if (BCryptHashData(hash, buffer.data(), bytesRead, 0) < 0) {
                goto cleanup;
            }
        }
    }

    success = BCryptFinishHash(hash, output, 32, 0) >= 0;

cleanup:
    if (hash != nullptr) {
        BCryptDestroyHash(hash);
    }
    if (algorithm != nullptr) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
    }
    CloseHandle(file);
    return success;
}

struct ExecutableImageLayout {
    const IMAGE_NT_HEADERS64* headers = nullptr;
    const IMAGE_SECTION_HEADER* sections = nullptr;
    std::uint16_t sectionCount = 0;
    std::uint32_t imageSize = 0;
};

const IMAGE_SECTION_HEADER* FindImageSection(
    const ExecutableImageLayout& image, std::uintptr_t rva,
    std::size_t size) {
    if (size == 0 || rva >= image.imageSize ||
        size > static_cast<std::size_t>(image.imageSize - rva)) {
        return nullptr;
    }

    for (std::uint16_t index = 0; index < image.sectionCount; ++index) {
        const IMAGE_SECTION_HEADER& section = image.sections[index];
        const std::uintptr_t start = section.VirtualAddress;
        const std::uintptr_t span = std::max<std::uintptr_t>(
            section.Misc.VirtualSize, section.SizeOfRawData);
        if (rva >= start && rva - start < span &&
            size <= span - static_cast<std::size_t>(rva - start)) {
            return &section;
        }
    }
    return nullptr;
}

bool ReadExecutableImageLayout(ExecutableImageLayout& image) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_executableBase);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        dos->e_lfanew > 0x100000) {
        Log("Executable does not have a valid DOS/PE header; patch not installed.");
        return false;
    }

    const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        g_executableBase + static_cast<std::uintptr_t>(dos->e_lfanew));
    if (headers->Signature != IMAGE_NT_SIGNATURE ||
        headers->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        headers->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        headers->FileHeader.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64) ||
        headers->FileHeader.NumberOfSections == 0 ||
        headers->FileHeader.NumberOfSections > 96 ||
        headers->OptionalHeader.SizeOfImage == 0) {
        Log("Executable is not a structurally valid PE32+ x64 image; patch not installed.");
        return false;
    }

    image.headers = headers;
    image.sections = IMAGE_FIRST_SECTION(headers);
    image.sectionCount = headers->FileHeader.NumberOfSections;
    image.imageSize = headers->OptionalHeader.SizeOfImage;
    return true;
}

bool ValidateImageRange(const ExecutableImageLayout& image,
                        std::uintptr_t rva, std::size_t size,
                        DWORD requiredCharacteristics,
                        DWORD forbiddenCharacteristics,
                        const char* description) {
    const IMAGE_SECTION_HEADER* section = FindImageSection(image, rva, size);
    if (section == nullptr ||
        (section->Characteristics & requiredCharacteristics) != requiredCharacteristics ||
        (section->Characteristics & forbiddenCharacteristics) != 0) {
        Log("Executable layout check failed for %s at RVA 0x%llX; patch not installed.",
            description, static_cast<unsigned long long>(rva));
        return false;
    }
    return true;
}

bool ValidateCodeRange(const ExecutableImageLayout& image,
                       std::uintptr_t rva, std::size_t size,
                       const char* description) {
    return ValidateImageRange(
        image, rva, size, IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE,
        IMAGE_SCN_MEM_WRITE, description);
}

bool ValidateMutableDataRange(const ExecutableImageLayout& image,
                              std::uintptr_t rva, std::size_t size,
                              const char* description) {
    return ValidateImageRange(
        image, rva, size, IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE,
        IMAGE_SCN_MEM_EXECUTE, description);
}

bool ValidateVtable(const ExecutableImageLayout& image,
                    const VtableLayout& vtable,
                    const char* description) {
    const std::size_t entriesToValidate = vtable.targets.size();
    if (!ValidateImageRange(image, vtable.rva,
                            entriesToValidate * sizeof(std::uintptr_t),
                            IMAGE_SCN_MEM_READ,
                            IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE,
                            description)) {
        return false;
    }

    const auto* entries = reinterpret_cast<const std::uintptr_t*>(
        g_executableBase + vtable.rva);
    for (std::size_t index = 0; index < entriesToValidate; ++index) {
        if (entries[index] < g_executableBase) {
            Log("Executable layout check failed for %s entry %llu; patch not installed.",
                description, static_cast<unsigned long long>(index));
            return false;
        }
        const std::uintptr_t targetRva = entries[index] - g_executableBase;
        if (targetRva != vtable.targets[index] ||
            !ValidateCodeRange(image, targetRva, 1, description)) {
            Log("Executable call relationship check failed for %s entry %llu; "
                "patch not installed.", description,
                static_cast<unsigned long long>(index));
            return false;
        }
    }
    return true;
}

bool ValidateHookSite(const ExecutableImageLayout& image,
                      const HookSiteLayout& site,
                      const char* description) {
    return site.length >= 14 && site.length <= site.bytes.size() &&
           ValidateCodeRange(image, site.rva, site.length, description) &&
           memcmp(reinterpret_cast<const void*>(g_executableBase + site.rva),
                  site.bytes.data(), site.length) == 0;
}

bool ValidateViewCopyCallRelationship(const ExecutableImageLayout& image) {
    if (!ValidateCodeRange(image, g_layout->copyCallsiteRva, 5,
                           "renderer view-copy call site") ||
        !ValidateCodeRange(image, g_layout->copyViewRva, sizeof(kExpectedCopyViewBytes),
                           "renderer view-copy target")) {
        return false;
    }

    const auto* callsite = reinterpret_cast<const unsigned char*>(
        g_executableBase + g_layout->copyCallsiteRva);
    if (callsite[0] != 0xE8) {
        Log("Renderer view-copy site is not a direct call; patch not installed.");
        return false;
    }
    std::int32_t displacement = 0;
    memcpy(&displacement, callsite + 1, sizeof(displacement));
    const std::uintptr_t target = static_cast<std::uintptr_t>(
        static_cast<std::int64_t>(g_executableBase + g_layout->copyCallsiteRva + 5) +
        displacement);
    if (target != g_executableBase + g_layout->copyViewRva ||
        memcmp(reinterpret_cast<const void*>(g_executableBase + g_layout->copyViewRva),
               kExpectedCopyViewBytes, sizeof(kExpectedCopyViewBytes)) != 0) {
        Log("Renderer view-copy call relationship does not match the supported layout; "
            "patch not installed.");
        return false;
    }
    return true;
}

bool ValidateVtableSlot(const ExecutableImageLayout& image,
                        std::uintptr_t vtableRva, std::size_t slotOffset,
                        std::uintptr_t expectedTarget,
                        const std::array<unsigned char, 16>& expectedBytes,
                        const char* description) {
    if (!ValidateImageRange(image, vtableRva + slotOffset, sizeof(std::uintptr_t),
                            IMAGE_SCN_MEM_READ,
                            IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE,
                            description)) {
        return false;
    }
    std::uintptr_t entry = 0;
    memcpy(&entry, reinterpret_cast<const void*>(g_executableBase + vtableRva + slotOffset),
           sizeof(entry));
    if (entry != g_executableBase + expectedTarget ||
        !ValidateCodeRange(image, expectedTarget, expectedBytes.size(), description) ||
        memcmp(reinterpret_cast<const void*>(g_executableBase + expectedTarget),
               expectedBytes.data(), expectedBytes.size()) != 0) {
        Log("Executable call relationship check failed for %s (vtable RVA 0x%llX "
            "slot 0x%llX); patch not installed.", description,
            static_cast<unsigned long long>(vtableRva),
            static_cast<unsigned long long>(slotOffset));
        return false;
    }
    return true;
}

bool ValidateCodeSignature(const ExecutableImageLayout& image, std::uintptr_t rva,
                           const std::array<unsigned char, 16>& bytes,
                           const char* description) {
    return ValidateCodeRange(image, rva, bytes.size(), description) &&
           memcmp(reinterpret_cast<const void*>(g_executableBase + rva), bytes.data(),
                  bytes.size()) == 0;
}

bool ValidateSourceLevelLayout(const ExecutableImageLayout& image) {
    const GameBuildLayout& layout = *g_layout;
    if (!ValidateVtable(image, layout.renderWorldVtable, "render-world vtable") ||
        !ValidateVtableSlot(image, layout.renderWorldVtable.rva,
                            layout.renderWorldFlushSlot, layout.renderWorldFlushRva,
                            layout.renderWorldFlushBytes, "render-world flush slot")) {
        return false;
    }
    for (const VtableLayout* vtable : {&layout.renderModelStaticVtable,
                                       &layout.skinnedModelVtable}) {
        if (!ValidateVtable(image, *vtable, "render-model vtable") ||
            !ValidateVtableSlot(image, vtable->rva, layout.renderModelMarkDirtySlot,
                                layout.renderModelMarkDirtyRva,
                                layout.renderModelMarkDirtyBytes,
                                "render-model MarkDirty slot") ||
            !ValidateVtableSlot(image, vtable->rva, layout.renderModelCommitSlot,
                                layout.renderModelCommitRva,
                                layout.renderModelCommitBytes,
                                "render-model Commit slot")) {
            return false;
        }
    }
    return ValidateVtable(image, layout.assemblyVtable, "assembly render-model vtable") &&
           ValidateVtableSlot(image, layout.assemblyVtable.rva,
                              layout.renderModelMarkDirtySlot,
                              layout.assemblyMarkDirtyRva,
                              layout.assemblyMarkDirtyBytes,
                              "assembly MarkDirty slot") &&
           ValidateVtableSlot(image, layout.assemblyVtable.rva,
                              layout.renderModelCommitSlot,
                              layout.renderModelCommitRva,
                              layout.renderModelCommitBytes,
                              "assembly Commit slot");
}

bool ValidateHookSignatures(const ExecutableImageLayout& image) {
    const bool rendererModelFeatures =
        g_stabilizeFirstPersonHands || g_interpolateWorldTransforms ||
        g_interpolateCinematicTransforms;
    const bool skeletalFeatures =
        g_interpolateWorldSkeletons || g_interpolateFirstPersonSkeletons ||
        g_interpolateCinematicSkeletons;

    if (rendererModelFeatures) {
        if (!ValidateHookSite(image, g_layout->renderModelGpuCopy,
                              "renderer model GPU-copy hook") ||
            !ValidateVtable(image, g_layout->renderModelStaticVtable,
                            "static render-model vtable") ||
            !ValidateVtable(image, g_layout->skinnedModelVtable,
                            "skinned render-model vtable")) {
            Log("Renderer model correction layout/signature validation failed; "
                "patch not installed.");
            return false;
        }
    }

    if (skeletalFeatures) {
        if (!ValidateHookSite(image, g_layout->skinnedPoseUpload,
                              "skinned-pose upload hook") ||
            !ValidateVtable(image, g_layout->skinnedModelVtable,
                            "skinned render-model vtable")) {
            Log("Skeletal correction layout/signature validation failed; "
                "patch not installed.");
            return false;
        }
    }

    if (g_interpolateShadowTransforms && g_layout->shadowCasterBuildSupported) {
        for (const HookSiteLayout& site : g_layout->shadowCasterBuild) {
            if (!ValidateHookSite(image, site, "shadow caster-build hook")) {
                Log("Shadow correction layout/signature validation failed; "
                    "patch not installed.");
                return false;
            }
        }
    }

    if (g_sourceLevelTransforms && g_layout->sourceLevelSupported &&
        !ValidateSourceLevelLayout(image)) {
        Log("Source-level transform layout/signature validation failed; "
            "patch not installed.");
        return false;
    }
    return true;
}

bool ValidateMouseLookDeltaSite(const ExecutableImageLayout& image) {
    const std::uintptr_t slotRva =
        g_layout->gameVtable.rva + kGameClockDeltaVtableSlot * sizeof(std::uintptr_t);
    if (!ValidateCodeRange(image, g_layout->mouseLookDeltaSiteRva,
                           sizeof(kExpectedMouseLookDeltaSite), "mouse-look delta read") ||
        !ValidateImageRange(image, slotRva, sizeof(std::uintptr_t), IMAGE_SCN_MEM_READ,
                            IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE,
                            "idGameLocal clock-delta slot")) {
        return false;
    }
    std::uintptr_t accessor = 0;
    memcpy(&accessor, reinterpret_cast<const void*>(g_executableBase + slotRva), sizeof(accessor));
    if (memcmp(reinterpret_cast<const void*>(g_executableBase + g_layout->mouseLookDeltaSiteRva),
               kExpectedMouseLookDeltaSite, sizeof(kExpectedMouseLookDeltaSite)) != 0 ||
        accessor != g_executableBase + g_layout->clockDeltaAccessorRva) {
        Log("Mouse-look delta read does not match the %s layout.", g_layout->name);
        return false;
    }
    return true;
}

bool ValidateSelectedLayout(const ExecutableImageLayout& image) {
    return ValidateViewCopyCallRelationship(image) &&
           ValidateMutableDataRange(image, g_layout->gamePointerRva,
                                    sizeof(std::uintptr_t),
                                    "idGameLocal pointer") &&
           ValidateVtable(image, g_layout->gameVtable, "idGameLocal vtable") &&
           (!g_unlockAbove120 ||
            (ValidateMutableDataRange(image, g_layout->frameSpinningRva, sizeof(LONG),
                                      "frame-spinning cvar cache") &&
             ValidateMutableDataRange(image, g_layout->tripleBufferingRva, sizeof(LONG),
                                      "triple-buffering cvar cache"))) &&
           (!g_stabilizeMouseSensitivity ||
            (ValidateMutableDataRange(image, g_layout->fixMouseSensibilityRva,
                                      sizeof(LONG),
                                      "mouse-sensitivity cvar cache") &&
             ValidateMouseLookDeltaSite(image))) &&
           (!g_enableAdaptiveInterpolation || !g_fullInterpolationInCutscenes ||
            ValidateVtable(image, g_layout->cinematicGameLogicStateVtable,
                           "cinematic game-logic state vtable")) &&
           ValidateHookSignatures(image);
}

// Returns the layout whose SHA-256 matches the executable, or nullptr when the
// hash is unknown or could not be computed.
const GameBuildLayout* IdentifyExecutableByHash(const wchar_t* path) {
    unsigned char actualHash[32]{};
    if (!ComputeFileSha256(path, actualHash)) {
        Log("Unable to hash Dishonored2.exe; continuing with runtime layout validation.");
        return nullptr;
    }

    for (const GameBuildLayout* layout : kKnownLayouts) {
        if (memcmp(actualHash, layout->sha256.data(), sizeof(actualHash)) == 0) {
            Log("Recognized the validated %s executable SHA-256.", layout->name);
            return layout;
        }
    }

    char hashText[65]{};
    for (std::size_t index = 0; index < sizeof(actualHash); ++index) {
        sprintf_s(hashText + index * 2, sizeof(hashText) - index * 2,
                  "%02X", actualHash[index]);
    }
    Log("Executable SHA-256 %s is not a reference hash; attempting strict "
        "runtime layout validation.", hashText);
    return nullptr;
}

bool VerifyExecutableLayout() {
    wchar_t path[MAX_PATH]{};
    const DWORD pathLength = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (pathLength == 0 || pathLength >= MAX_PATH) {
        Log("Unable to obtain the executable path; patch not installed.");
        return false;
    }

    const wchar_t* filename = wcsrchr(path, L'\\');
    filename = filename == nullptr ? path : filename + 1;
    if (_wcsicmp(filename, L"Dishonored2.exe") != 0) {
        Log("Host executable is not Dishonored2.exe; patch not installed.");
        return false;
    }

    const GameBuildLayout* recognized = IdentifyExecutableByHash(path);

    ExecutableImageLayout image{};
    if (!ReadExecutableImageLayout(image)) {
        return false;
    }

    // A recognized hash pins the layout. Otherwise every known layout is tried
    // in turn, and each must pass the full strict validation on its own.
    const GameBuildLayout* selected = nullptr;
    for (const GameBuildLayout* layout : kKnownLayouts) {
        if (recognized != nullptr && layout != recognized) {
            continue;
        }
        if (recognized == nullptr) {
            Log("Trying the %s layout.", layout->name);
        }
        g_layout = layout;
        if (ValidateSelectedLayout(image)) {
            selected = layout;
            break;
        }
    }
    if (selected == nullptr) {
        g_layout = &kGogLayout;
        Log("Executable layout does not match a known layout profile (no layout passed "
            "strict validation); patch not installed.");
        return false;
    }

    if (g_interpolateShadowTransforms && !selected->shadowCasterBuildSupported) {
        g_interpolateShadowTransforms = false;
        Log("ShadowTransforms is not yet supported on the %s executable; "
            "shadow-transform interpolation was disabled.", selected->name);
    }
    if (g_autoContinueLoadScreen &&
        (!selected->autoContinueSupported || !g_sourceLevelTransforms ||
         !ValidateMutableDataRange(image, selected->commonObjectRva, 0x2000,
                                   "idCommonLocal object"))) {
        g_autoContinueLoadScreen = false;
        Log("AutoContinueLoadScreen is not supported on this executable; it was "
            "disabled.");
    }
    if (g_sourceLevelTransforms && !selected->sourceLevelSupported) {
        g_sourceLevelTransforms = false;
        g_sourceLevelWrites = false;
        g_sourceLevelHands = false;
        Log("SourceLevelTransforms is not supported on the %s executable; the "
            "source-level layer was disabled and the per-draw path is used.",
            selected->name);
    }

    Log("Executable passed strict runtime layout validation as %s; all enabled "
        "correction paths were validated before hook installation.",
        selected->name);
    return true;
}

double Clamp(double value, double minimum, double maximum) {
    return std::max(minimum, std::min(maximum, value));
}

bool IsFinite(const Transform& transform) {
    if (!std::isfinite(transform.origin.x) || !std::isfinite(transform.origin.y) ||
        !std::isfinite(transform.origin.z)) {
        return false;
    }
    for (float value : transform.axis) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    return true;
}

Quaternion Normalize(Quaternion value) {
    const double length = std::sqrt(value.w * value.w + value.x * value.x +
                                    value.y * value.y + value.z * value.z);
    if (!(length > 1.0e-12) || !std::isfinite(length)) {
        return {1.0, 0.0, 0.0, 0.0};
    }
    value.w /= length;
    value.x /= length;
    value.y /= length;
    value.z /= length;
    return value;
}

double QuaternionDot(const Quaternion& a, const Quaternion& b) {
    return a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
}

Quaternion MatrixToQuaternion(const float matrix[9]) {
    Quaternion result{};
    const double m00 = matrix[0];
    const double m01 = matrix[1];
    const double m02 = matrix[2];
    const double m10 = matrix[3];
    const double m11 = matrix[4];
    const double m12 = matrix[5];
    const double m20 = matrix[6];
    const double m21 = matrix[7];
    const double m22 = matrix[8];
    const double trace = m00 + m11 + m22;

    if (trace > 0.0) {
        const double scale = std::sqrt(trace + 1.0) * 2.0;
        result.w = 0.25 * scale;
        result.x = (m21 - m12) / scale;
        result.y = (m02 - m20) / scale;
        result.z = (m10 - m01) / scale;
    } else if (m00 > m11 && m00 > m22) {
        const double scale = std::sqrt(1.0 + m00 - m11 - m22) * 2.0;
        result.w = (m21 - m12) / scale;
        result.x = 0.25 * scale;
        result.y = (m01 + m10) / scale;
        result.z = (m02 + m20) / scale;
    } else if (m11 > m22) {
        const double scale = std::sqrt(1.0 + m11 - m00 - m22) * 2.0;
        result.w = (m02 - m20) / scale;
        result.x = (m01 + m10) / scale;
        result.y = 0.25 * scale;
        result.z = (m12 + m21) / scale;
    } else {
        const double scale = std::sqrt(1.0 + m22 - m00 - m11) * 2.0;
        result.w = (m10 - m01) / scale;
        result.x = (m02 + m20) / scale;
        result.y = (m12 + m21) / scale;
        result.z = 0.25 * scale;
    }
    return Normalize(result);
}

void QuaternionToMatrix(const Quaternion& input, float matrix[9]) {
    const Quaternion q = Normalize(input);
    const double xx = q.x * q.x;
    const double yy = q.y * q.y;
    const double zz = q.z * q.z;
    const double xy = q.x * q.y;
    const double xz = q.x * q.z;
    const double yz = q.y * q.z;
    const double wx = q.w * q.x;
    const double wy = q.w * q.y;
    const double wz = q.w * q.z;

    matrix[0] = static_cast<float>(1.0 - 2.0 * (yy + zz));
    matrix[1] = static_cast<float>(2.0 * (xy - wz));
    matrix[2] = static_cast<float>(2.0 * (xz + wy));
    matrix[3] = static_cast<float>(2.0 * (xy + wz));
    matrix[4] = static_cast<float>(1.0 - 2.0 * (xx + zz));
    matrix[5] = static_cast<float>(2.0 * (yz - wx));
    matrix[6] = static_cast<float>(2.0 * (xz - wy));
    matrix[7] = static_cast<float>(2.0 * (yz + wx));
    matrix[8] = static_cast<float>(1.0 - 2.0 * (xx + yy));
}

Quaternion SlerpUnclamped(Quaternion from, Quaternion to, double alpha) {
    from = Normalize(from);
    to = Normalize(to);
    double dot = QuaternionDot(from, to);
    if (dot < 0.0) {
        to = {-to.w, -to.x, -to.y, -to.z};
        dot = -dot;
    }
    dot = Clamp(dot, -1.0, 1.0);

    if (dot > 0.9995) {
        return Normalize({
            from.w + alpha * (to.w - from.w),
            from.x + alpha * (to.x - from.x),
            from.y + alpha * (to.y - from.y),
            from.z + alpha * (to.z - from.z),
        });
    }

    const double theta = std::acos(dot);
    const double sine = std::sin(theta);
    if (std::abs(sine) < 1.0e-12) {
        return from;
    }
    const double fromWeight = std::sin((1.0 - alpha) * theta) / sine;
    const double toWeight = std::sin(alpha * theta) / sine;
    return Normalize({
        from.w * fromWeight + to.w * toWeight,
        from.x * fromWeight + to.x * toWeight,
        from.y * fromWeight + to.y * toWeight,
        from.z * fromWeight + to.z * toWeight,
    });
}

double PositionDistance(const Transform& a, const Transform& b) {
    const double x = b.origin.x - a.origin.x;
    const double y = b.origin.y - a.origin.y;
    const double z = b.origin.z - a.origin.z;
    return std::sqrt(x * x + y * y + z * z);
}

double RotationDistanceDegrees(const Transform& a, const Transform& b) {
    const Quaternion qa = MatrixToQuaternion(a.axis);
    const Quaternion qb = MatrixToQuaternion(b.axis);
    const double dot = Clamp(std::abs(QuaternionDot(qa, qb)), 0.0, 1.0);
    return 2.0 * std::acos(dot) * 180.0 / kPi;
}

Transform ReadTransform(const void* view) {
    const auto* bytes = static_cast<const unsigned char*>(view);
    Transform result{};
    float origin[3]{};
    memcpy(origin, bytes + kViewOriginOffset, sizeof(origin));
    result.origin = {origin[0], origin[1], origin[2]};
    memcpy(result.axis, bytes + kViewAxisOffset, sizeof(result.axis));
    return result;
}

bool OriginsAreDuplicated(const void* view) {
    const auto* bytes = static_cast<const unsigned char*>(view);
    float primary[3]{};
    float duplicate[3]{};
    memcpy(primary, bytes + kViewOriginOffset, sizeof(primary));
    memcpy(duplicate, bytes + kViewOriginDuplicateOffset, sizeof(duplicate));
    return memcmp(primary, duplicate, sizeof(primary)) == 0;
}

void WriteTransform(void* view, const Transform& transform) {
    auto* bytes = static_cast<unsigned char*>(view);
    const float origin[3] = {
        static_cast<float>(transform.origin.x),
        static_cast<float>(transform.origin.y),
        static_cast<float>(transform.origin.z),
    };
    memcpy(bytes + kViewOriginOffset, origin, sizeof(origin));
    memcpy(bytes + kViewOriginDuplicateOffset, origin, sizeof(origin));
    memcpy(bytes + kViewAxisOffset, transform.axis, sizeof(transform.axis));
}

bool IsReadableMemory(const void* address, std::size_t size) {
    if (address == nullptr || size == 0) {
        return false;
    }
    const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(address);
    if (start > std::numeric_limits<std::uintptr_t>::max() - size) {
        return false;
    }
    MEMORY_BASIC_INFORMATION information{};
    if (VirtualQuery(address, &information, sizeof(information)) == 0 ||
        information.State != MEM_COMMIT ||
        (information.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    const DWORD protection = information.Protect & 0xFF;
    const bool readable = protection == PAGE_READONLY || protection == PAGE_READWRITE ||
                          protection == PAGE_WRITECOPY || protection == PAGE_EXECUTE_READ ||
                          protection == PAGE_EXECUTE_READWRITE ||
                          protection == PAGE_EXECUTE_WRITECOPY;
    const std::uintptr_t regionEnd =
        reinterpret_cast<std::uintptr_t>(information.BaseAddress) + information.RegionSize;
    return readable && start + size <= regionEnd;
}

// Hot hook paths validate the same few heap regions on every call. Each
// thread remembers recently validated committed, readable regions and accepts
// addresses inside them for a short presentation-frame window instead of
// issuing a VirtualQuery per check.
constexpr std::size_t kReadableRegionCacheSize = 8;
constexpr std::uint64_t kReadableRegionCacheFrames = 16;

struct ReadableRegionCacheEntry {
    std::uintptr_t start = 0;
    std::uintptr_t end = 0;
    std::uint64_t serial = 0;
};

thread_local std::array<ReadableRegionCacheEntry, kReadableRegionCacheSize>
    t_readableRegions{};
thread_local std::size_t t_readableRegionNext = 0;

bool IsReadableMemoryCached(const void* address, std::size_t size) {
    if (address == nullptr || size == 0) {
        return false;
    }
    const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(address);
    if (start > std::numeric_limits<std::uintptr_t>::max() - size) {
        return false;
    }
    const std::uintptr_t end = start + size;
    const std::uint64_t serial = g_presentationSerial.load(std::memory_order_relaxed);
    for (const ReadableRegionCacheEntry& entry : t_readableRegions) {
        if (start >= entry.start && end <= entry.end &&
            serial - entry.serial <= kReadableRegionCacheFrames) {
            return true;
        }
    }
    MEMORY_BASIC_INFORMATION information{};
    if (VirtualQuery(address, &information, sizeof(information)) == 0 ||
        information.State != MEM_COMMIT ||
        (information.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    const DWORD protection = information.Protect & 0xFF;
    const bool readable = protection == PAGE_READONLY || protection == PAGE_READWRITE ||
                          protection == PAGE_WRITECOPY || protection == PAGE_EXECUTE_READ ||
                          protection == PAGE_EXECUTE_READWRITE ||
                          protection == PAGE_EXECUTE_WRITECOPY;
    const std::uintptr_t regionStart =
        reinterpret_cast<std::uintptr_t>(information.BaseAddress);
    const std::uintptr_t regionEnd = regionStart + information.RegionSize;
    if (!readable || end > regionEnd) {
        return false;
    }
    ReadableRegionCacheEntry& slot =
        t_readableRegions[t_readableRegionNext++ % kReadableRegionCacheSize];
    slot.start = regionStart;
    slot.end = regionEnd;
    slot.serial = serial;
    return true;
}

bool IsExecutableMemory(const void* address) {
    MEMORY_BASIC_INFORMATION information{};
    if (address == nullptr || VirtualQuery(address, &information, sizeof(information)) == 0 ||
        information.State != MEM_COMMIT ||
        (information.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    const DWORD protection = information.Protect & 0xFF;
    return protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
           protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
}

bool IsPlayerDepthHackObject(const void* object) {
    if (object == nullptr) {
        return false;
    }
    float depthHack = 0.0f;
    memcpy(&depthHack, static_cast<const unsigned char*>(object) +
                           kRenderModelDepthHackOffset, sizeof(depthHack));
    return std::isfinite(depthHack) && depthHack > 0.0f && depthHack < 100.0f;
}

Matrix4 MultiplyMatrices4(const Matrix4& left, const Matrix4& right) {
    Matrix4 result{};
    for (int row = 0; row < 4; ++row) {
        for (int column = 0; column < 4; ++column) {
            double value = 0.0;
            for (int inner = 0; inner < 4; ++inner) {
                value += static_cast<double>(left.values[row * 4 + inner]) *
                         static_cast<double>(right.values[inner * 4 + column]);
            }
            result.values[row * 4 + column] = static_cast<float>(value);
        }
    }
    return result;
}

bool IsFinite(const Matrix4& matrix) {
    for (float value : matrix.values) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    return true;
}

Matrix4 TransformMatrix(const Transform& transform) {
    Matrix4 result{};
    result.values[0] = transform.axis[0];
    result.values[1] = transform.axis[3];
    result.values[2] = transform.axis[6];
    result.values[3] = static_cast<float>(transform.origin.x);
    result.values[4] = transform.axis[1];
    result.values[5] = transform.axis[4];
    result.values[6] = transform.axis[7];
    result.values[7] = static_cast<float>(transform.origin.y);
    result.values[8] = transform.axis[2];
    result.values[9] = transform.axis[5];
    result.values[10] = transform.axis[8];
    result.values[11] = static_cast<float>(transform.origin.z);
    result.values[15] = 1.0f;
    return result;
}

Matrix4 InvertRigidTransform(const Matrix4& matrix) {
    Matrix4 result{};
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            result.values[row * 4 + column] = matrix.values[column * 4 + row];
        }
        result.values[row * 4 + 3] =
            -(result.values[row * 4] * matrix.values[3] +
              result.values[row * 4 + 1] * matrix.values[7] +
              result.values[row * 4 + 2] * matrix.values[11]);
    }
    result.values[15] = 1.0f;
    return result;
}

bool BuildCameraCorrection(const Transform& rawCamera, const Transform& outputCamera,
                           Matrix4& delta, Matrix4& inverseDelta) {
    if (!IsFinite(rawCamera) || !IsFinite(outputCamera) ||
        PositionDistance(rawCamera, outputCamera) > kMaximumPositionJump ||
        RotationDistanceDegrees(rawCamera, outputCamera) > kMaximumRotationJumpDegrees) {
        return false;
    }
    const Matrix4 raw = TransformMatrix(rawCamera);
    const Matrix4 output = TransformMatrix(outputCamera);
    const Matrix4 inverseRaw = InvertRigidTransform(raw);
    const Matrix4 inverseOutput = InvertRigidTransform(output);
    delta = MultiplyMatrices4(output, inverseRaw);
    inverseDelta = MultiplyMatrices4(raw, inverseOutput);
    return IsFinite(delta) && IsFinite(inverseDelta);
}

void PublishRenderCorrection(const Transform& rawCamera, const Transform& outputCamera) {
    Matrix4 delta{};
    Matrix4 inverseDelta{};
    const bool valid = BuildCameraCorrection(rawCamera, outputCamera, delta, inverseDelta);

    AcquireSRWLockExclusive(&g_renderCorrectionLock);
    g_renderCorrection.previousDelta = g_renderCorrection.currentDelta;
    g_renderCorrection.previousInverseDelta = g_renderCorrection.currentInverseDelta;
    g_renderCorrection.previousValid = g_renderCorrection.currentValid;
    g_renderCorrection.currentDelta = delta;
    g_renderCorrection.currentInverseDelta = inverseDelta;
    g_renderCorrection.currentRawCamera = TransformMatrix(rawCamera);
    g_renderCorrection.currentOutputCamera = TransformMatrix(outputCamera);
    g_renderCorrection.currentValid = valid;
    ++g_renderCorrection.serial;
    ReleaseSRWLockExclusive(&g_renderCorrectionLock);
}

bool ReadRenderCorrection(RenderCorrectionState& state) {
    AcquireSRWLockShared(&g_renderCorrectionLock);
    state = g_renderCorrection;
    ReleaseSRWLockShared(&g_renderCorrectionLock);
    if (!state.currentValid) {
        return false;
    }
    if (!state.previousValid) {
        state.previousDelta = state.currentDelta;
        state.previousInverseDelta = state.currentInverseDelta;
        state.previousValid = true;
    }
    return true;
}

Matrix4 ReadMatrix(const unsigned char* object, std::size_t offset) {
    Matrix4 result{};
    memcpy(&result, object + offset, sizeof(result));
    return result;
}

void WriteMatrix(unsigned char* object, std::size_t offset, const Matrix4& matrix) {
    memcpy(object + offset, &matrix, sizeof(matrix));
}

bool CorrectMatrixSet(unsigned char* object,
                      std::size_t modelOffset, std::size_t inverseModelOffset,
                      std::size_t modelViewOffset, std::size_t modelViewProjectionOffset,
                      const Matrix4& delta, const Matrix4& inverseDelta) {
    const Matrix4 model = ReadMatrix(object, modelOffset);
    const Matrix4 inverseModel = ReadMatrix(object, inverseModelOffset);
    const Matrix4 modelView = ReadMatrix(object, modelViewOffset);
    const Matrix4 modelViewProjection = ReadMatrix(object, modelViewProjectionOffset);
    if (!IsFinite(model) || !IsFinite(inverseModel) || !IsFinite(modelView) ||
        !IsFinite(modelViewProjection)) {
        return false;
    }

    const Matrix4 correctedModel = MultiplyMatrices4(delta, model);
    const Matrix4 correctedInverseModel = MultiplyMatrices4(inverseModel, inverseDelta);
    const Matrix4 modelToCorrectedModel = MultiplyMatrices4(inverseModel, correctedModel);
    const Matrix4 correctedModelView = MultiplyMatrices4(modelView, modelToCorrectedModel);
    const Matrix4 correctedModelViewProjection =
        MultiplyMatrices4(modelViewProjection, modelToCorrectedModel);
    if (!IsFinite(correctedModel) || !IsFinite(correctedInverseModel) ||
        !IsFinite(correctedModelView) || !IsFinite(correctedModelViewProjection)) {
        return false;
    }

    WriteMatrix(object, modelOffset, correctedModel);
    WriteMatrix(object, inverseModelOffset, correctedInverseModel);
    WriteMatrix(object, modelViewOffset, correctedModelView);
    WriteMatrix(object, modelViewProjectionOffset, correctedModelViewProjection);
    return true;
}

bool CorrectRenderModelClone(unsigned char* object, const RenderCorrectionState& state) {
    return CorrectMatrixSet(object,
                            kRenderModelMatrixOffset,
                            kRenderModelInverseMatrixOffset,
                            kRenderModelViewMatrixOffset,
                            kRenderModelMvpMatrixOffset,
                            state.currentDelta,
                            state.currentInverseDelta) &&
           CorrectMatrixSet(object,
                            kRenderModelPreviousMatrixOffset,
                            kRenderModelPreviousInverseMatrixOffset,
                            kRenderModelPreviousViewMatrixOffset,
                            kRenderModelPreviousMvpMatrixOffset,
                            state.previousDelta,
                            state.previousInverseDelta);
}

struct WorldMatrixCorrection {
    Matrix4 currentDelta{};
    Matrix4 currentInverseDelta{};
    Matrix4 previousDelta{};
    Matrix4 previousInverseDelta{};
    std::uint64_t presentationSerial = 0;
};

bool ReadRigidTransform(const Matrix4& matrix, Transform& transform) {
    if (!IsFinite(matrix) || std::abs(matrix.values[12]) > 1.0e-3f ||
        std::abs(matrix.values[13]) > 1.0e-3f ||
        std::abs(matrix.values[14]) > 1.0e-3f ||
        std::abs(matrix.values[15] - 1.0f) > 1.0e-3f) {
        return false;
    }

    const auto lengthSquared = [&](int row) {
        const double x = matrix.values[row * 4];
        const double y = matrix.values[row * 4 + 1];
        const double z = matrix.values[row * 4 + 2];
        return x * x + y * y + z * z;
    };
    const auto dotRows = [&](int left, int right) {
        return static_cast<double>(matrix.values[left * 4]) *
                   matrix.values[right * 4] +
               static_cast<double>(matrix.values[left * 4 + 1]) *
                   matrix.values[right * 4 + 1] +
               static_cast<double>(matrix.values[left * 4 + 2]) *
                   matrix.values[right * 4 + 2];
    };
    for (int row = 0; row < 3; ++row) {
        if (std::abs(lengthSquared(row) - 1.0) > 1.0e-2) {
            return false;
        }
    }
    if (std::abs(dotRows(0, 1)) > 1.0e-2 ||
        std::abs(dotRows(0, 2)) > 1.0e-2 ||
        std::abs(dotRows(1, 2)) > 1.0e-2) {
        return false;
    }
    const double determinant =
        matrix.values[0] * (matrix.values[5] * matrix.values[10] -
                            matrix.values[6] * matrix.values[9]) -
        matrix.values[1] * (matrix.values[4] * matrix.values[10] -
                            matrix.values[6] * matrix.values[8]) +
        matrix.values[2] * (matrix.values[4] * matrix.values[9] -
                            matrix.values[5] * matrix.values[8]);
    if (std::abs(determinant - 1.0) > 2.0e-2) {
        return false;
    }

    transform.origin = {matrix.values[3], matrix.values[7], matrix.values[11]};
    transform.axis[0] = matrix.values[0];
    transform.axis[1] = matrix.values[4];
    transform.axis[2] = matrix.values[8];
    transform.axis[3] = matrix.values[1];
    transform.axis[4] = matrix.values[5];
    transform.axis[5] = matrix.values[9];
    transform.axis[6] = matrix.values[2];
    transform.axis[7] = matrix.values[6];
    transform.axis[8] = matrix.values[10];
    return IsFinite(transform);
}

bool ReadWorldTransform(const Matrix4& matrix, Transform& transform,
                        double& uniformScale, bool& reflected) {
    reflected = false;
    if (ReadRigidTransform(matrix, transform)) {
        uniformScale = 1.0;
        return true;
    }
    if (!IsFinite(matrix) || std::abs(matrix.values[12]) > 1.0e-3f ||
        std::abs(matrix.values[13]) > 1.0e-3f ||
        std::abs(matrix.values[14]) > 1.0e-3f ||
        std::abs(matrix.values[15] - 1.0f) > 1.0e-3f) {
        return false;
    }

    double lengths[3]{};
    for (int row = 0; row < 3; ++row) {
        const double x = matrix.values[row * 4];
        const double y = matrix.values[row * 4 + 1];
        const double z = matrix.values[row * 4 + 2];
        lengths[row] = std::sqrt(x * x + y * y + z * z);
    }
    uniformScale = (lengths[0] + lengths[1] + lengths[2]) / 3.0;
    if (!(uniformScale > 1.0e-4) || uniformScale > 100.0 ||
        std::abs(lengths[0] - uniformScale) > uniformScale * 1.0e-3 ||
        std::abs(lengths[1] - uniformScale) > uniformScale * 1.0e-3 ||
        std::abs(lengths[2] - uniformScale) > uniformScale * 1.0e-3) {
        return false;
    }

    Matrix4 normalized = matrix;
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            normalized.values[row * 4 + column] = static_cast<float>(
                normalized.values[row * 4 + column] / uniformScale);
        }
    }
    if (ReadRigidTransform(normalized, transform)) {
        return true;
    }

    // A transform with negative determinant is not representable by a
    // quaternion on its own. Factor a fixed local-X reflection out of the
    // matrix, interpolate the remaining proper rotation, then restore the
    // reflection when rebuilding the matrix. This admits rigid mirrored
    // render models without weakening the existing shear/non-uniform-scale
    // rejection.
    for (int row = 0; row < 3; ++row) {
        normalized.values[row * 4] = -normalized.values[row * 4];
    }
    if (!ReadRigidTransform(normalized, transform)) {
        return false;
    }
    reflected = true;
    return true;
}

Matrix4 TransformMatrixWithUniformScale(const Transform& transform,
                                         double uniformScale, bool reflected) {
    Matrix4 result = TransformMatrix(transform);
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            result.values[row * 4 + column] = static_cast<float>(
                result.values[row * 4 + column] * uniformScale);
        }
    }
    if (reflected) {
        for (int row = 0; row < 3; ++row) {
            result.values[row * 4] = -result.values[row * 4];
        }
    }
    return result;
}

bool InvertAffineTransform(const Matrix4& matrix, Matrix4& inverse) {
    if (!IsFinite(matrix) || std::abs(matrix.values[12]) > 1.0e-3f ||
        std::abs(matrix.values[13]) > 1.0e-3f ||
        std::abs(matrix.values[14]) > 1.0e-3f ||
        std::abs(matrix.values[15] - 1.0f) > 1.0e-3f) {
        return false;
    }
    const double a = matrix.values[0];
    const double b = matrix.values[1];
    const double c = matrix.values[2];
    const double d = matrix.values[4];
    const double e = matrix.values[5];
    const double f = matrix.values[6];
    const double g = matrix.values[8];
    const double h = matrix.values[9];
    const double i = matrix.values[10];
    const double determinant =
        a * (e * i - f * h) - b * (d * i - f * g) +
        c * (d * h - e * g);
    if (!std::isfinite(determinant) || std::abs(determinant) < 1.0e-8) {
        return false;
    }
    const double reciprocal = 1.0 / determinant;
    inverse = {};
    inverse.values[0] = static_cast<float>((e * i - f * h) * reciprocal);
    inverse.values[1] = static_cast<float>((c * h - b * i) * reciprocal);
    inverse.values[2] = static_cast<float>((b * f - c * e) * reciprocal);
    inverse.values[4] = static_cast<float>((f * g - d * i) * reciprocal);
    inverse.values[5] = static_cast<float>((a * i - c * g) * reciprocal);
    inverse.values[6] = static_cast<float>((c * d - a * f) * reciprocal);
    inverse.values[8] = static_cast<float>((d * h - e * g) * reciprocal);
    inverse.values[9] = static_cast<float>((b * g - a * h) * reciprocal);
    inverse.values[10] = static_cast<float>((a * e - b * d) * reciprocal);
    inverse.values[3] =
        -(inverse.values[0] * matrix.values[3] +
          inverse.values[1] * matrix.values[7] +
          inverse.values[2] * matrix.values[11]);
    inverse.values[7] =
        -(inverse.values[4] * matrix.values[3] +
          inverse.values[5] * matrix.values[7] +
          inverse.values[6] * matrix.values[11]);
    inverse.values[11] =
        -(inverse.values[8] * matrix.values[3] +
          inverse.values[9] * matrix.values[7] +
          inverse.values[10] * matrix.values[11]);
    inverse.values[15] = 1.0f;
    return IsFinite(inverse);
}

bool InterpolateWorldMatrices(const Matrix4& previous, const Matrix4& current,
                              double alpha, Matrix4& result) {
    Transform from{};
    Transform to{};
    double fromScale = 1.0;
    double toScale = 1.0;
    bool fromReflected = false;
    bool toReflected = false;
    if (!ReadWorldTransform(previous, from, fromScale, fromReflected) ||
        !ReadWorldTransform(current, to, toScale, toReflected) ||
        fromReflected != toReflected) {
        return false;
    }
    Transform output{};
    output.origin = {
        from.origin.x + alpha * (to.origin.x - from.origin.x),
        from.origin.y + alpha * (to.origin.y - from.origin.y),
        from.origin.z + alpha * (to.origin.z - from.origin.z),
    };
    QuaternionToMatrix(SlerpUnclamped(MatrixToQuaternion(from.axis),
                                      MatrixToQuaternion(to.axis), alpha),
                       output.axis);
    const double outputScale = fromScale + alpha * (toScale - fromScale);
    result = TransformMatrixWithUniformScale(output, outputScale, fromReflected);
    return true;
}

bool WorldMatricesDiffer(const Matrix4& left, const Matrix4& right,
                         double positionEpsilon = 1.0e-4,
                         double rotationEpsilonDegrees = 1.0e-3,
                         double scaleEpsilon = 1.0e-4) {
    Transform leftTransform{};
    Transform rightTransform{};
    double leftScale = 1.0;
    double rightScale = 1.0;
    bool leftReflected = false;
    bool rightReflected = false;
    if (!ReadWorldTransform(left, leftTransform, leftScale, leftReflected) ||
        !ReadWorldTransform(right, rightTransform, rightScale, rightReflected)) {
        return true;
    }
    return leftReflected != rightReflected ||
           PositionDistance(leftTransform, rightTransform) > positionEpsilon ||
           RotationDistanceDegrees(leftTransform, rightTransform) >
               rotationEpsilonDegrees ||
           std::abs(leftScale - rightScale) > scaleEpsilon;
}

bool BuildWorldCorrection(const Matrix4& raw, const Matrix4& output,
                          Matrix4& delta, Matrix4& inverseDelta) {
    Transform rawTransform{};
    Transform outputTransform{};
    double rawScale = 1.0;
    double outputScale = 1.0;
    bool rawReflected = false;
    bool outputReflected = false;
    Matrix4 inverseRaw{};
    Matrix4 inverseOutput{};
    if (!ReadWorldTransform(raw, rawTransform, rawScale, rawReflected) ||
        !ReadWorldTransform(output, outputTransform, outputScale,
                            outputReflected) ||
        rawReflected != outputReflected ||
        !InvertAffineTransform(raw, inverseRaw) ||
        !InvertAffineTransform(output, inverseOutput)) {
        return false;
    }
    delta = MultiplyMatrices4(output, inverseRaw);
    inverseDelta = MultiplyMatrices4(raw, inverseOutput);
    return IsFinite(delta) && IsFinite(inverseDelta);
}

bool MatricesNearlyEqual(const Matrix4& left, const Matrix4& right,
                         double epsilon = 2.0e-5) {
    for (std::size_t index = 0; index < 16; ++index) {
        if (std::abs(static_cast<double>(left.values[index]) -
                     static_cast<double>(right.values[index])) > epsilon) {
            return false;
        }
    }
    return true;
}

bool ValidateWorldTransformInterpolationMath() {
    Transform from{};
    Transform to{};
    from.origin = {1.0, -2.0, 3.0};
    to.origin = {9.0, 6.0, -5.0};
    QuaternionToMatrix({0.984807753012208, 0.0, 0.0, 0.173648177666930},
                       from.axis);
    QuaternionToMatrix({0.642787609686539, 0.0, 0.0, 0.766044443118978},
                       to.axis);
    const Matrix4 mirroredFrom =
        TransformMatrixWithUniformScale(from, 1.0, true);
    const Matrix4 mirroredTo =
        TransformMatrixWithUniformScale(to, 1.5, true);

    Matrix4 atStart{};
    Matrix4 atEnd{};
    Matrix4 midpoint{};
    if (!InterpolateWorldMatrices(mirroredFrom, mirroredTo, 0.0, atStart) ||
        !InterpolateWorldMatrices(mirroredFrom, mirroredTo, 1.0, atEnd) ||
        !InterpolateWorldMatrices(mirroredFrom, mirroredTo, 0.5, midpoint) ||
        !MatricesNearlyEqual(atStart, mirroredFrom) ||
        !MatricesNearlyEqual(atEnd, mirroredTo)) {
        return false;
    }

    Transform midpointTransform{};
    double midpointScale = 1.0;
    bool midpointReflected = false;
    if (!ReadWorldTransform(midpoint, midpointTransform, midpointScale,
                            midpointReflected) ||
        !midpointReflected || std::abs(midpointScale - 1.25) > 2.0e-5) {
        return false;
    }

    Matrix4 correction{};
    Matrix4 inverseCorrection{};
    if (!BuildWorldCorrection(mirroredTo, midpoint, correction,
                              inverseCorrection)) {
        return false;
    }

    const Matrix4 properTo = TransformMatrixWithUniformScale(to, 1.5, false);
    Matrix4 rejectedOutput{};
    if (InterpolateWorldMatrices(mirroredFrom, properTo, 0.5,
                                 rejectedOutput)) {
        return false;
    }

    Transform identity{};
    QuaternionToMatrix({1.0, 0.0, 0.0, 0.0}, identity.axis);
    Matrix4 nonUniform = TransformMatrixWithUniformScale(identity, 1.0, false);
    nonUniform.values[0] = 1.25f;
    Transform rejectedTransform{};
    double rejectedScale = 1.0;
    bool rejectedReflected = false;
    return !ReadWorldTransform(nonUniform, rejectedTransform, rejectedScale,
                               rejectedReflected);
}

std::size_t WorldTransformHash(const void* renderModel, const void* owner) {
    std::uintptr_t value = reinterpret_cast<std::uintptr_t>(renderModel) >> 4;
    value ^= (reinterpret_cast<std::uintptr_t>(owner) >> 4) +
             static_cast<std::uintptr_t>(0x9E3779B97F4A7C15ULL) +
             (value << 6) + (value >> 2);
    return static_cast<std::size_t>(value) & (kWorldTransformCapacity - 1);
}

std::uint64_t MatrixContentHash(const Matrix4& matrix) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(&matrix);
    std::uint64_t hash = 1469598103934665603ULL;
    for (std::size_t index = 0; index < sizeof(matrix); ++index) {
        hash ^= bytes[index];
        hash *= 1099511628211ULL;
    }
    return hash == 0 ? 1 : hash;
}

std::size_t ShadowMatrixPointerHash(const void* matrix) {
    std::uintptr_t value = reinterpret_cast<std::uintptr_t>(matrix) >> 4;
    value ^= value >> 17;
    value *= static_cast<std::uintptr_t>(0x9E3779B97F4A7C15ULL);
    return static_cast<std::size_t>(value) &
           (kShadowCorrectionCapacity - 1);
}

std::size_t ShadowMatrixContentHash(std::uint64_t matrixHash) {
    matrixHash ^= matrixHash >> 33;
    matrixHash *= 0xff51afd7ed558ccdULL;
    matrixHash ^= matrixHash >> 33;
    return static_cast<std::size_t>(matrixHash) &
           (kShadowCorrectionCapacity - 1);
}

bool MatrixElementsDiffer(const Matrix4& left, const Matrix4& right,
                          float epsilon = 1.0e-4f) {
    for (std::size_t index = 0; index < 16; ++index) {
        if (std::abs(left.values[index] - right.values[index]) > epsilon) {
            return true;
        }
    }
    return false;
}

NonRigidWorldTrack* FindNonRigidWorldTrack(const void* renderModel,
                                           const void* owner,
                                           std::uint64_t presentationSerial,
                                           bool create) {
    static_assert((kNonRigidTrackCapacity & (kNonRigidTrackCapacity - 1)) == 0,
                  "Non-rigid track capacity must be a power of two");
    const std::size_t base =
        WorldTransformHash(renderModel, owner) & (kNonRigidTrackCapacity - 1);
    NonRigidWorldTrack* empty = nullptr;
    NonRigidWorldTrack* stale = nullptr;
    for (std::size_t probe = 0; probe < kNonRigidTrackProbeLimit; ++probe) {
        NonRigidWorldTrack& entry =
            g_nonRigidWorldTracks[(base + probe) & (kNonRigidTrackCapacity - 1)];
        if (entry.renderModel == renderModel && entry.owner == owner) {
            return &entry;
        }
        if (entry.renderModel == nullptr && empty == nullptr) {
            empty = &entry;
        } else if (entry.renderModel != nullptr && stale == nullptr &&
                   entry.lastSeenSerial + kWorldTransformStaleFrames <
                       presentationSerial) {
            stale = &entry;
        }
    }
    if (!create) {
        return nullptr;
    }
    NonRigidWorldTrack* result = empty != nullptr ? empty : stale;
    if (result == nullptr) {
        g_nonRigidTrackCapacityMissCount.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    *result = {};
    result->renderModel = renderModel;
    result->owner = owner;
    result->diagnosticId =
        g_nextNonRigidTrackId.fetch_add(1, std::memory_order_relaxed);
    result->firstSeenSerial = presentationSerial;
    return result;
}

void RecordNonRigidWorldModel(const void* renderModel, const void* owner,
                              const PresentationContext& context,
                              const Matrix4& current, bool currentRigid,
                              bool previousRigid) {
    AcquireSRWLockExclusive(&g_worldTransformLock);
    NonRigidWorldTrack* track =
        FindNonRigidWorldTrack(renderModel, owner, context.serial, false);
    if (track == nullptr) {
        track = FindNonRigidWorldTrack(renderModel, owner, context.serial, true);
        if (track != nullptr) {
            track->simulationTime = context.simulationTime;
            track->current = current;
        }
    } else if (context.simulationTime > track->simulationTime + kTimeEpsilon) {
        if (MatrixElementsDiffer(track->current, current)) {
            if (track->changes == 0) {
                track->firstChangeSerial = context.serial;
            }
            track->lastChangeSerial = context.serial;
            ++track->changes;
        }
        track->simulationTime = context.simulationTime;
        track->current = current;
    } else if (context.simulationTime < track->simulationTime - kTimeEpsilon) {
        track->simulationTime = context.simulationTime;
        track->current = current;
    }
    if (track != nullptr) {
        track->lastSeenSerial = context.serial;
        track->currentRigid = currentRigid;
        track->previousRigid = previousRigid;
    }
    ReleaseSRWLockExclusive(&g_worldTransformLock);
}

WorldTransformTrack* FindWorldTransformTrack(const void* renderModel, const void* owner,
                                             std::uint64_t presentationSerial,
                                             bool create) {
    static_assert((kWorldTransformCapacity & (kWorldTransformCapacity - 1)) == 0,
                  "World transform capacity must be a power of two");
    const std::size_t base = WorldTransformHash(renderModel, owner);
    WorldTransformTrack* empty = nullptr;
    WorldTransformTrack* stale = nullptr;
    for (std::size_t probe = 0; probe < kWorldTransformProbeLimit; ++probe) {
        WorldTransformTrack& entry =
            g_worldTransforms[(base + probe) & (kWorldTransformCapacity - 1)];
        if (entry.renderModel == renderModel && entry.owner == owner) {
            return &entry;
        }
        if (entry.renderModel == nullptr && empty == nullptr) {
            empty = &entry;
        } else if (entry.renderModel != nullptr && stale == nullptr &&
                   entry.lastSeenSerial + kWorldTransformStaleFrames <
                       presentationSerial) {
            stale = &entry;
        }
    }
    if (!create) {
        return nullptr;
    }
    WorldTransformTrack* result = empty != nullptr ? empty : stale;
    if (result == nullptr) {
        g_worldTransformCapacityMissCount.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    *result = {};
    result->renderModel = renderModel;
    result->owner = owner;
    result->diagnosticId =
        g_nextWorldTrackId.fetch_add(1, std::memory_order_relaxed);
    result->firstSeenSerial = presentationSerial;
    return result;
}

// Ownerless exact-skinned models are limited to small cinematic controls,
// except during slow motion, where full characters (for example in takedowns)
// may also be ownerless. Every identity, rigidity, and continuity guard still
// applies.
std::uint32_t OwnerlessSkinnedJointLimit() {
    return g_slowMotionActive.load(std::memory_order_relaxed)
        ? static_cast<std::uint32_t>(kMaximumJointCount)
        : kMaximumCinematicJointCount;
}

bool IsEligibleWorldRenderModel(const void* renderModel, const void*& owner,
                                 std::uintptr_t& vtable,
                                 const void*& modelAsset,
                                 bool& cinematic) {
    cinematic = false;
    g_worldDiagnostics.candidates.fetch_add(1, std::memory_order_relaxed);
    if (renderModel == nullptr) {
        return false;
    }
    memcpy(&vtable, renderModel, sizeof(vtable));
    const bool exactStatic =
        vtable == g_executableBase + g_layout->renderModelStaticVtable.rva;
    const bool exactSkinned =
        vtable == g_executableBase + g_layout->skinnedModelVtable.rva;
    if (!exactStatic && !exactSkinned) {
        g_worldDiagnostics.vtableRejected.fetch_add(1, std::memory_order_relaxed);
        if (vtable >= g_executableBase) {
            const std::uintptr_t rva = vtable - g_executableBase;
            for (ObservedWorldVtable& observation : g_observedWorldVtables) {
                std::uintptr_t observed = observation.rva.load(std::memory_order_relaxed);
                if (observed == rva) {
                    observation.count.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                if (observed == 0 &&
                    observation.rva.compare_exchange_strong(
                        observed, rva, std::memory_order_relaxed)) {
                    observation.count.store(1, std::memory_order_relaxed);
                    break;
                }
            }
        }
        return false;
    }
    std::uint32_t jointCount = 0;
    if (exactStatic) {
        if (!g_interpolateWorldTransforms) {
            return false;
        }
        g_worldDiagnostics.exactStaticType.fetch_add(
            1, std::memory_order_relaxed);
    } else {
        g_worldDiagnostics.exactSkinnedType.fetch_add(
            1, std::memory_order_relaxed);
        if ((!(g_interpolateWorldTransforms &&
                g_interpolateWorldSkeletons) &&
             !g_interpolateCinematicTransforms) ||
            renderModel == nullptr) {
            return false;
        }
        const auto* skinnedBytes =
            static_cast<const unsigned char*>(renderModel);
        std::uint32_t packedPaddedJointCount = 0;
        memcpy(&modelAsset, skinnedBytes + kSkinnedModelAssetOffset,
               sizeof(modelAsset));
        memcpy(&jointCount, skinnedBytes + kSkinnedTrueJointCountOffset,
               sizeof(jointCount));
        memcpy(&packedPaddedJointCount,
               skinnedBytes + kSkinnedPosePaddedCountOffset,
               sizeof(packedPaddedJointCount));
        const std::uint32_t paddedJointCount =
            packedPaddedJointCount & 0x00FFFFFFU;
        if (modelAsset == nullptr ||
            modelAsset == nullptr || jointCount == 0 ||
            jointCount > kMaximumJointCount ||
            paddedJointCount != ((jointCount + 7U) & ~7U) ||
            paddedJointCount > kMaximumJointCount) {
            return false;
        }
    }
    float depthHack = 0.0f;
    memcpy(&depthHack, static_cast<const unsigned char*>(renderModel) +
                           kRenderModelDepthHackOffset, sizeof(depthHack));
    if (!std::isfinite(depthHack) || std::abs(depthHack) > 1.0e-6f) {
        g_worldDiagnostics.depthHackRejected.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    memcpy(&owner, static_cast<const unsigned char*>(renderModel) +
                       kRenderModelOwnerOffset, sizeof(owner));
    if (owner == nullptr) {
        if (!exactSkinned || !g_interpolateCinematicTransforms ||
            jointCount > OwnerlessSkinnedJointLimit()) {
            g_worldDiagnostics.ownerRejected.fetch_add(
                1, std::memory_order_relaxed);
            return false;
        }
        owner = modelAsset;
        cinematic = true;
        g_worldDiagnostics.cinematicEligible.fetch_add(
            1, std::memory_order_relaxed);
        if (jointCount > kMaximumCinematicJointCount) {
            g_worldDiagnostics.slowMotionCharacters.fetch_add(
                1, std::memory_order_relaxed);
        }
    } else if (exactSkinned &&
               (!g_interpolateWorldTransforms ||
                !g_interpolateWorldSkeletons)) {
        return false;
    }
    g_worldDiagnostics.eligible.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool BuildWorldTransformCorrection(const void* renderModel,
                                   const PresentationContext& context,
                                   WorldMatrixCorrection& correction) {
    const void* owner = nullptr;
    const void* modelAsset = nullptr;
    std::uintptr_t vtable = 0;
    bool cinematic = false;
    if (!context.valid ||
        !IsEligibleWorldRenderModel(renderModel, owner, vtable, modelAsset,
                                    cinematic)) {
        return false;
    }
    const auto* bytes = static_cast<const unsigned char*>(renderModel);
    const Matrix4 rawCurrent = ReadMatrix(bytes, kRenderModelMatrixOffset);
    const Matrix4 rawPrevious = ReadMatrix(bytes, kRenderModelPreviousMatrixOffset);
    Transform rawCurrentTransform{};
    Transform rawPreviousTransform{};
    const bool currentRigid = ReadRigidTransform(rawCurrent, rawCurrentTransform);
    const bool previousRigid = ReadRigidTransform(rawPrevious, rawPreviousTransform);
    double currentScale = 1.0;
    double previousScale = 1.0;
    bool currentReflected = false;
    bool previousReflected = false;
    const bool currentSupported = currentRigid ||
        ReadWorldTransform(rawCurrent, rawCurrentTransform, currentScale,
                           currentReflected);
    const bool previousSupported = previousRigid ||
        ReadWorldTransform(rawPrevious, rawPreviousTransform, previousScale,
                           previousReflected);
    if (!currentSupported || !previousSupported) {
        g_worldDiagnostics.nonRigidRejected.fetch_add(1, std::memory_order_relaxed);
        if (!currentSupported) {
            g_worldDiagnostics.currentNonRigidRejected.fetch_add(
                1, std::memory_order_relaxed);
        }
        if (!previousSupported) {
            g_worldDiagnostics.previousNonRigidRejected.fetch_add(
                1, std::memory_order_relaxed);
        }
        RecordNonRigidWorldModel(renderModel, owner, context, rawCurrent,
                                 currentRigid, previousRigid);
        return false;
    }
    if (currentReflected != previousReflected) {
        g_worldDiagnostics.reflectionParityRejected.fetch_add(
            1, std::memory_order_relaxed);
        return false;
    }
    if (std::abs(currentScale - 1.0) > 1.0e-4 ||
        std::abs(previousScale - 1.0) > 1.0e-4) {
        g_worldDiagnostics.uniformScaled.fetch_add(1, std::memory_order_relaxed);
    }
    if (currentReflected || previousReflected) {
        g_worldDiagnostics.reflectedRigid.fetch_add(1, std::memory_order_relaxed);
    }
    g_worldDiagnostics.rigid.fetch_add(1, std::memory_order_relaxed);

    AcquireSRWLockExclusive(&g_worldTransformLock);
    WorldTransformTrack* track =
        FindWorldTransformTrack(renderModel, owner, context.serial, false);
    if (track == nullptr) {
        track = FindWorldTransformTrack(renderModel, owner, context.serial, true);
        if (track == nullptr) {
            ReleaseSRWLockExclusive(&g_worldTransformLock);
            return false;
        }
        track->currentTime = context.simulationTime;
        track->current = rawCurrent;
        track->currentMatrixHash = MatrixContentHash(rawCurrent);
        track->reflected = currentReflected;
        track->vtable = vtable;
        track->modelAsset = modelAsset;
        track->lastSeenSerial = context.serial;
        g_worldDiagnostics.tracksCreated.fetch_add(1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_worldTransformLock);
        return false;
    }

    if (track->vtable != vtable || track->modelAsset != modelAsset) {
        const std::uint64_t diagnosticId =
            g_nextWorldTrackId.fetch_add(1, std::memory_order_relaxed);
        *track = {};
        track->renderModel = renderModel;
        track->owner = owner;
        track->modelAsset = modelAsset;
        track->vtable = vtable;
        track->diagnosticId = diagnosticId;
        track->firstSeenSerial = context.serial;
        track->currentTime = context.simulationTime;
        track->current = rawCurrent;
        track->currentMatrixHash = MatrixContentHash(rawCurrent);
        track->reflected = currentReflected;
        track->lastSeenSerial = context.serial;
        g_worldDiagnostics.tracksCreated.fetch_add(1,
                                                   std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_worldTransformLock);
        return false;
    }

    track->lastSeenSerial = context.serial;
    const double maximumInterval = kMaximumWorldStateInterval * context.intervalScale;
    if (context.simulationTime < track->currentTime - kTimeEpsilon ||
        context.simulationTime - track->currentTime > maximumInterval) {
        g_worldDiagnostics.discontinuityRejected.fetch_add(1,
                                                           std::memory_order_relaxed);
        const void* savedModel = track->renderModel;
        const void* savedOwner = track->owner;
        const void* savedModelAsset = track->modelAsset;
        const std::uintptr_t savedVtable = track->vtable;
        const std::uint64_t savedDiagnosticId = track->diagnosticId;
        const std::uint64_t savedFirstSeenSerial = track->firstSeenSerial;
        const std::uint64_t savedFirstMotionSerial = track->firstMotionSerial;
        const std::uint64_t savedLastMotionSerial = track->lastMotionSerial;
        const std::uint64_t savedLastCorrectionSerial =
            track->lastCorrectionSerial;
        const std::uint64_t savedMotionSamples = track->motionSamples;
        const std::uint64_t savedCorrectionBuilds = track->correctionBuilds;
        const std::uint64_t savedReportedMotionSamples =
            track->reportedMotionSamples;
        const std::uint64_t savedReportedCorrectionBuilds =
            track->reportedCorrectionBuilds;
        const std::uint64_t savedDiscontinuities = track->discontinuities + 1;
        *track = {};
        track->renderModel = savedModel;
        track->owner = savedOwner;
        track->modelAsset = savedModelAsset;
        track->vtable = savedVtable;
        track->diagnosticId = savedDiagnosticId;
        track->firstSeenSerial = savedFirstSeenSerial;
        track->firstMotionSerial = savedFirstMotionSerial;
        track->lastMotionSerial = savedLastMotionSerial;
        track->lastCorrectionSerial = savedLastCorrectionSerial;
        track->motionSamples = savedMotionSamples;
        track->correctionBuilds = savedCorrectionBuilds;
        track->reportedMotionSamples = savedReportedMotionSamples;
        track->reportedCorrectionBuilds = savedReportedCorrectionBuilds;
        track->discontinuities = savedDiscontinuities;
        track->currentTime = context.simulationTime;
        track->current = rawCurrent;
        track->currentMatrixHash = MatrixContentHash(rawCurrent);
        track->reflected = currentReflected;
        track->lastSeenSerial = context.serial;
        ReleaseSRWLockExclusive(&g_worldTransformLock);
        return false;
    }

    if (context.simulationTime > track->currentTime + kTimeEpsilon) {
        const bool moved = WorldMatricesDiffer(track->current, rawCurrent);
        track->previousTime = track->currentTime;
        track->previous = track->current;
        track->currentTime = context.simulationTime;
        track->current = rawCurrent;
        track->currentMatrixHash = MatrixContentHash(rawCurrent);
        track->hasPair = true;
        g_worldDiagnostics.samplePairs.fetch_add(1, std::memory_order_relaxed);
        if (moved) {
            g_worldDiagnostics.moving.fetch_add(1, std::memory_order_relaxed);
            if (track->motionSamples == 0) {
                track->firstMotionSerial = context.serial;
            }
            track->lastMotionSerial = context.serial;
            ++track->motionSamples;
            if (currentReflected) {
                g_worldDiagnostics.reflectedMoving.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
    } else if (WorldMatricesDiffer(track->current, rawCurrent)) {
        // More than one root transform for the same model and simulation time
        // is ambiguous (for example a reused/transient renderer object).
        track->current = rawCurrent;
        track->currentMatrixHash = MatrixContentHash(rawCurrent);
        track->hasPair = false;
        track->hasLastPresented = false;
        g_worldDiagnostics.sameTimeMutationRejected.fetch_add(
            1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_worldTransformLock);
        return false;
    }

    const double interval = track->currentTime - track->previousTime;
    Transform previousTransform{};
    Transform currentTransform{};
    double trackedPreviousScale = 1.0;
    double trackedCurrentScale = 1.0;
    bool trackedPreviousReflected = false;
    bool trackedCurrentReflected = false;
    const bool trackedPreviousSupported =
        ReadWorldTransform(track->previous, previousTransform,
                           trackedPreviousScale, trackedPreviousReflected);
    const bool trackedCurrentSupported =
        ReadWorldTransform(track->current, currentTransform,
                           trackedCurrentScale, trackedCurrentReflected);
    const bool reflectionParityMismatch =
        trackedPreviousSupported && trackedCurrentSupported &&
        trackedPreviousReflected != trackedCurrentReflected;
    const bool invalidPair = !track->hasPair || !(interval > kTimeEpsilon) ||
                             interval > maximumInterval ||
                             !trackedPreviousSupported ||
                             !trackedCurrentSupported ||
                             reflectionParityMismatch;
    const bool excessiveJump =
        !invalidPair &&
        (PositionDistance(previousTransform, currentTransform) >
             kMaximumWorldPositionJump ||
         RotationDistanceDegrees(previousTransform, currentTransform) >
             kMaximumWorldRotationJumpDegrees ||
         trackedCurrentScale / trackedPreviousScale > 1.10 ||
         trackedPreviousScale / trackedCurrentScale > 1.10);
    if (invalidPair || excessiveJump) {
        if (reflectionParityMismatch) {
            g_worldDiagnostics.reflectionParityRejected.fetch_add(
                1, std::memory_order_relaxed);
        }
        if (excessiveJump) {
            g_worldDiagnostics.jumpRejected.fetch_add(1, std::memory_order_relaxed);
        }
        track->hasPair = false;
        track->hasLastPresented = false;
        ReleaseSRWLockExclusive(&g_worldTransformLock);
        return false;
    }

    // Extrapolate at most one tick, which slow motion lengthens.
    const double targetTime = Clamp(
        context.scaledTime, track->previousTime,
        track->currentTime + kNativeSimulationStep * context.intervalScale);
    const double alpha =
        PresentBehindActive(context.intervalScale)
            ? PresentBehindAlpha(context.scaledTime - context.presentDelay, track->previousTime, track->currentTime)
            : (targetTime - track->previousTime) / interval;
    Matrix4 target{};
    if (!InterpolateWorldMatrices(track->previous, track->current, alpha,
                                  target)) {
        track->hasPair = false;
        track->hasLastPresented = false;
        g_worldDiagnostics.reflectionParityRejected.fetch_add(
            1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_worldTransformLock);
        return false;
    }

    if (track->lastPresentedSerial != context.serial) {
        if (track->hasLastPresented &&
            track->lastPresentedSerial + 1 == context.serial) {
            track->previousPresented = track->lastPresented;
        } else {
            track->previousPresented = target;
        }
        track->lastPresented = target;
        track->lastPresentedSerial = context.serial;
        track->hasLastPresented = true;
    }

    correction.presentationSerial = context.serial;
    const bool currentChanged = WorldMatricesDiffer(rawCurrent, target);
    const bool previousChanged =
        WorldMatricesDiffer(rawPrevious, track->previousPresented);
    const bool valid =
        BuildWorldCorrection(rawCurrent, target, correction.currentDelta,
                             correction.currentInverseDelta) &&
        BuildWorldCorrection(rawPrevious, track->previousPresented,
                             correction.previousDelta,
                             correction.previousInverseDelta);
    const bool corrected = valid && (currentChanged || previousChanged);
    if (corrected) {
        track->lastCorrectionSerial = context.serial;
        ++track->correctionBuilds;
        if (track->reflected) {
            g_worldDiagnostics.reflectedAdjusted.fetch_add(
                1, std::memory_order_relaxed);
        }
        if (cinematic) {
            g_worldDiagnostics.cinematicAdjusted.fetch_add(
                1, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockExclusive(&g_worldTransformLock);
    return corrected;
}

// First-person models follow the camera, which the camera correction already
// moves to its presentation pose. A model that also moves relative to the
// camera, such as the held weapon following the animated hand, otherwise keeps
// that relative motion at the tick rate. Track each model's transform relative
// to the raw camera across simulation samples, evaluate it at the same alpha as
// the first-person palettes, and place it under the presented camera.
constexpr std::size_t kFirstPersonTrackCapacity = 64;

struct FirstPersonTrack {
    const void* renderModel = nullptr;
    const void* owner = nullptr;
    std::uintptr_t vtable = 0;
    std::uint64_t lastSeenSerial = 0;
    bool hasPair = false;
    double previousTime = 0.0;
    double currentTime = 0.0;
    // Model matrices relative to the raw camera.
    Matrix4 previous{};
    Matrix4 current{};
    bool hasLastPresented = false;
    std::uint64_t lastPresentedSerial = 0;
    Matrix4 lastPresented{};
    Matrix4 previousPresented{};
};

struct FirstPersonTransformDiagnostics {
    std::atomic<std::uint64_t> candidates{0};
    std::atomic<std::uint64_t> tracksCreated{0};
    std::atomic<std::uint64_t> moving{0};
    std::atomic<std::uint64_t> adjusted{0};
    std::atomic<std::uint64_t> discontinuityRejected{0};
    std::atomic<std::uint64_t> sameTimeMutationRejected{0};
    std::atomic<std::uint64_t> jumpRejected{0};
    std::atomic<std::uint64_t> capacityMiss{0};
};

SRWLOCK g_firstPersonTrackLock = SRWLOCK_INIT;
std::array<FirstPersonTrack, kFirstPersonTrackCapacity> g_firstPersonTracks{};
FirstPersonTransformDiagnostics g_firstPersonTransformDiagnostics;
std::atomic<int> g_firstPersonTransformRenderState{0};

FirstPersonTrack* FindFirstPersonTrack(const void* renderModel, const void* owner,
                                       std::uint64_t serial) {
    FirstPersonTrack* empty = nullptr;
    FirstPersonTrack* stale = nullptr;
    for (FirstPersonTrack& track : g_firstPersonTracks) {
        if (track.renderModel == renderModel && track.owner == owner) {
            return &track;
        }
        if (track.renderModel == nullptr) {
            if (empty == nullptr) {
                empty = &track;
            }
        } else if (track.lastSeenSerial + kWorldTransformStaleFrames < serial &&
                   (stale == nullptr || track.lastSeenSerial < stale->lastSeenSerial)) {
            stale = &track;
        }
    }
    FirstPersonTrack* created = empty != nullptr ? empty : stale;
    if (created == nullptr) {
        g_firstPersonTransformDiagnostics.capacityMiss.fetch_add(
            1, std::memory_order_relaxed);
        return nullptr;
    }
    *created = {};
    created->renderModel = renderModel;
    created->owner = owner;
    g_firstPersonTransformDiagnostics.tracksCreated.fetch_add(
        1, std::memory_order_relaxed);
    return created;
}

// Returns false when the plain camera correction should be used instead: no
// usable history yet, or no motion relative to the camera.
// Evaluates a first-person model's motion relative to the camera at the
// presentation time. rawCurrent is the engine's committed matrix (the source-
// level path passes it from its track, since +0x20 may hold its own write).
bool EvaluateFirstPersonAttachment(const void* renderModel, std::uintptr_t vtable,
                                   const Matrix4& rawCurrent,
                                   const RenderCorrectionState& camera,
                                   const PresentationContext& context,
                                   Matrix4& presentedOut,
                                   Matrix4& previousPresentedOut) {
    g_firstPersonTransformDiagnostics.candidates.fetch_add(1, std::memory_order_relaxed);
    if (!context.valid) {
        return false;
    }
    const auto* bytes = static_cast<const unsigned char*>(renderModel);
    const void* owner = nullptr;
    memcpy(&owner, bytes + kRenderModelOwnerOffset, sizeof(owner));
    const Matrix4 local =
        MultiplyMatrices4(InvertRigidTransform(camera.currentRawCamera), rawCurrent);
    Transform localTransform{};
    double localScale = 1.0;
    bool localReflected = false;
    if (!ReadWorldTransform(local, localTransform, localScale, localReflected)) {
        return false;
    }

    AcquireSRWLockExclusive(&g_firstPersonTrackLock);
    FirstPersonTrack* track = FindFirstPersonTrack(renderModel, owner, context.serial);
    if (track == nullptr) {
        ReleaseSRWLockExclusive(&g_firstPersonTrackLock);
        return false;
    }
    const double maximumInterval = kMaximumWorldStateInterval * context.intervalScale;
    const bool fresh = track->lastSeenSerial == 0 || track->vtable != vtable;
    track->lastSeenSerial = context.serial;
    if (fresh || context.simulationTime < track->currentTime - kTimeEpsilon ||
        context.simulationTime - track->currentTime > maximumInterval) {
        if (!fresh) {
            g_firstPersonTransformDiagnostics.discontinuityRejected.fetch_add(
                1, std::memory_order_relaxed);
        }
        track->vtable = vtable;
        track->hasPair = false;
        track->hasLastPresented = false;
        track->currentTime = context.simulationTime;
        track->current = local;
        ReleaseSRWLockExclusive(&g_firstPersonTrackLock);
        return false;
    }
    if (context.simulationTime > track->currentTime + kTimeEpsilon) {
        track->previousTime = track->currentTime;
        track->previous = track->current;
        track->currentTime = context.simulationTime;
        track->current = local;
        track->hasPair = true;
        if (WorldMatricesDiffer(track->previous, track->current)) {
            g_firstPersonTransformDiagnostics.moving.fetch_add(
                1, std::memory_order_relaxed);
        }
    } else if (WorldMatricesDiffer(track->current, local)) {
        track->current = local;
        track->hasPair = false;
        track->hasLastPresented = false;
        g_firstPersonTransformDiagnostics.sameTimeMutationRejected.fetch_add(
            1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_firstPersonTrackLock);
        return false;
    }

    const double interval = track->currentTime - track->previousTime;
    Transform previousTransform{};
    Transform currentTransform{};
    double previousScale = 1.0;
    double currentScale = 1.0;
    bool previousReflected = false;
    bool currentReflected = false;
    if (!track->hasPair || !(interval > kTimeEpsilon) || interval > maximumInterval ||
        !WorldMatricesDiffer(track->previous, track->current) ||
        !ReadWorldTransform(track->previous, previousTransform, previousScale,
                            previousReflected) ||
        !ReadWorldTransform(track->current, currentTransform, currentScale,
                            currentReflected) ||
        previousReflected != currentReflected) {
        track->hasLastPresented = false;
        ReleaseSRWLockExclusive(&g_firstPersonTrackLock);
        return false;
    }
    if (PositionDistance(previousTransform, currentTransform) > kMaximumWorldPositionJump ||
        RotationDistanceDegrees(previousTransform, currentTransform) >
            kMaximumWorldRotationJumpDegrees ||
        currentScale / previousScale > 1.10 || previousScale / currentScale > 1.10) {
        track->hasPair = false;
        track->hasLastPresented = false;
        g_firstPersonTransformDiagnostics.jumpRejected.fetch_add(
            1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_firstPersonTrackLock);
        return false;
    }

    const double alpha =
        PresentBehindActive(context.intervalScale)
            ? PresentBehindAlpha(context.scaledTime - context.presentDelay, track->previousTime, track->currentTime)
            : Clamp((context.scaledTime - track->previousTime) / interval, kMinimumAlpha,
                    kMaximumAlpha);
    Matrix4 presentedLocal{};
    if (!InterpolateWorldMatrices(track->previous, track->current, alpha,
                                  presentedLocal)) {
        track->hasLastPresented = false;
        ReleaseSRWLockExclusive(&g_firstPersonTrackLock);
        return false;
    }
    const Matrix4 presented = MultiplyMatrices4(camera.currentOutputCamera, presentedLocal);
    if (track->lastPresentedSerial != context.serial) {
        track->previousPresented =
            track->hasLastPresented && track->lastPresentedSerial + 1 == context.serial
                ? track->lastPresented
                : presented;
        track->lastPresented = presented;
        track->lastPresentedSerial = context.serial;
        track->hasLastPresented = true;
    }
    previousPresentedOut = track->previousPresented;
    presentedOut = presented;
    ReleaseSRWLockExclusive(&g_firstPersonTrackLock);
    return true;
}

bool BuildFirstPersonCorrection(const void* renderModel, std::uintptr_t vtable,
                                const RenderCorrectionState& camera,
                                const PresentationContext& context,
                                WorldMatrixCorrection& correction) {
    const auto* bytes = static_cast<const unsigned char*>(renderModel);
    const Matrix4 rawCurrent = ReadMatrix(bytes, kRenderModelMatrixOffset);
    const Matrix4 rawPrevious = ReadMatrix(bytes, kRenderModelPreviousMatrixOffset);
    Matrix4 presented{};
    Matrix4 previousPresented{};
    if (!EvaluateFirstPersonAttachment(renderModel, vtable, rawCurrent, camera, context,
                                       presented, previousPresented)) {
        return false;
    }
    correction.presentationSerial = context.serial;
    if (!BuildWorldCorrection(rawCurrent, presented, correction.currentDelta,
                              correction.currentInverseDelta) ||
        !BuildWorldCorrection(rawPrevious, previousPresented, correction.previousDelta,
                              correction.previousInverseDelta)) {
        return false;
    }
    g_firstPersonTransformDiagnostics.adjusted.fetch_add(1, std::memory_order_relaxed);
    return true;
}

ShadowCorrectionEntry* FindShadowCorrectionByPointer(const void* matrix,
                                                     std::uint64_t serial,
                                                     bool create) {
    static_assert((kShadowCorrectionCapacity &
                   (kShadowCorrectionCapacity - 1)) == 0,
                  "Shadow correction capacity must be a power of two");
    const std::size_t base = ShadowMatrixPointerHash(matrix);
    ShadowCorrectionEntry* stale = nullptr;
    for (std::size_t probe = 0; probe < kShadowCorrectionProbeLimit; ++probe) {
        ShadowCorrectionEntry& entry =
            g_shadowCorrectionsByPointer[(base + probe) &
                                         (kShadowCorrectionCapacity - 1)];
        if (entry.matrix == matrix) {
            return &entry;
        }
        if (entry.matrix == nullptr) {
            if (!create) {
                return nullptr;
            }
            return &entry;
        }
        if (stale == nullptr &&
            entry.presentationSerial + kWorldTransformStaleFrames < serial) {
            stale = &entry;
        }
    }
    return create ? stale : nullptr;
}

ShadowCorrectionEntry* FindShadowCorrectionByContent(
    const void* matrix, std::uint64_t matrixHash, std::uint64_t serial,
    bool create) {
    const std::size_t base = ShadowMatrixContentHash(matrixHash);
    ShadowCorrectionEntry* stale = nullptr;
    for (std::size_t probe = 0; probe < kShadowCorrectionProbeLimit; ++probe) {
        ShadowCorrectionEntry& entry =
            g_shadowCorrectionsByContent[(base + probe) &
                                         (kShadowCorrectionCapacity - 1)];
        if (entry.matrix == matrix && entry.matrixHash == matrixHash) {
            return &entry;
        }
        if (entry.matrix == nullptr) {
            if (!create) {
                return nullptr;
            }
            return &entry;
        }
        if (stale == nullptr &&
            entry.presentationSerial + kWorldTransformStaleFrames < serial) {
            stale = &entry;
        }
    }
    return create ? stale : nullptr;
}

void PublishShadowCorrection(const void* renderModel,
                             const WorldMatrixCorrection& correction) {
    if (!RuntimeTransformInterpolationEnabled() ||
        !g_interpolateShadowTransforms ||
        renderModel == nullptr ||
        correction.presentationSerial == 0) {
        return;
    }
    const auto* matrix = static_cast<const unsigned char*>(renderModel) +
                         kRenderModelMatrixOffset;
    Matrix4 raw{};
    memcpy(&raw, matrix, sizeof(raw));
    const std::uint64_t matrixHash = MatrixContentHash(raw);

    bool pointerPublished = false;
    bool contentPublished = false;
    AcquireSRWLockExclusive(&g_shadowCorrectionLock);
    ShadowCorrectionEntry* pointerEntry = FindShadowCorrectionByPointer(
        matrix, correction.presentationSerial, true);
    ShadowCorrectionEntry* contentEntry = FindShadowCorrectionByContent(
        matrix, matrixHash, correction.presentationSerial, true);
    const ShadowCorrectionEntry value{
        matrix, matrixHash, correction.currentDelta,
        correction.presentationSerial};
    if (pointerEntry != nullptr) {
        *pointerEntry = value;
        pointerPublished = true;
    }
    if (contentEntry != nullptr) {
        *contentEntry = value;
        contentPublished = true;
    }
    ReleaseSRWLockExclusive(&g_shadowCorrectionLock);

    if (pointerPublished) {
        g_shadowCorrectionPublications.fetch_add(1,
                                                  std::memory_order_relaxed);
    } else {
        g_shadowCorrectionPointerCapacityMisses.fetch_add(
            1, std::memory_order_relaxed);
    }
    if (!contentPublished) {
        g_shadowCorrectionContentCapacityMisses.fetch_add(
            1, std::memory_order_relaxed);
    }
}

bool ReadShadowCorrection(const void* matrix, const Matrix4& raw,
                          std::uint64_t serial, Matrix4& delta) {
    bool direct = false;
    bool content = false;
    bool ambiguous = false;
    const std::uint64_t matrixHash = MatrixContentHash(raw);
    AcquireSRWLockShared(&g_shadowCorrectionLock);
    ShadowCorrectionEntry* pointerEntry =
        FindShadowCorrectionByPointer(matrix, serial, false);
    if (pointerEntry != nullptr &&
        pointerEntry->matrixHash == matrixHash &&
        pointerEntry->presentationSerial + kShadowCorrectionMaximumAge >= serial) {
        delta = pointerEntry->currentDelta;
        direct = true;
    } else {
        const std::size_t base = ShadowMatrixContentHash(matrixHash);
        const ShadowCorrectionEntry* match = nullptr;
        for (std::size_t probe = 0; probe < kShadowCorrectionProbeLimit; ++probe) {
            const ShadowCorrectionEntry& entry =
                g_shadowCorrectionsByContent[(base + probe) &
                                             (kShadowCorrectionCapacity - 1)];
            if (entry.matrix == nullptr) {
                break;
            }
            if (entry.matrixHash != matrixHash ||
                entry.presentationSerial + kShadowCorrectionMaximumAge < serial) {
                continue;
            }
            if (match == nullptr || match->matrix == entry.matrix) {
                match = &entry;
            } else {
                ambiguous = true;
                match = nullptr;
                break;
            }
        }
        if (match != nullptr) {
            delta = match->currentDelta;
            content = true;
        }
    }
    ReleaseSRWLockShared(&g_shadowCorrectionLock);

    if (direct) {
        g_shadowMatrixDirectMatches.fetch_add(1, std::memory_order_relaxed);
    } else if (content) {
        g_shadowMatrixContentMatches.fetch_add(1, std::memory_order_relaxed);
    } else if (ambiguous) {
        g_shadowMatrixAmbiguousMatches.fetch_add(1,
                                                  std::memory_order_relaxed);
    } else {
        g_shadowMatrixCacheMisses.fetch_add(1, std::memory_order_relaxed);
    }
    return direct || content;
}

bool BuildShadowMatrix(const float* source, Matrix4& corrected) {
    g_shadowMatrixCalls.fetch_add(1, std::memory_order_relaxed);
    if (!RuntimeTransformInterpolationEnabled() ||
        !g_interpolateShadowTransforms ||
        source == nullptr) {
        return false;
    }
    // The caster list can contain entries that the engine rejects before it
    // ever loads the full matrix.  The proxy builder examines entries before
    // those engine-side tests, so do not assume every non-null pointer is
    // currently readable merely because it occupies the matrix slot.
    if (source == nullptr) {
        g_shadowMatrixUnreadable.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Matrix4 raw{};
    memcpy(&raw, source, sizeof(raw));
    if (!IsFinite(raw)) {
        return false;
    }
    const std::uint64_t serial =
        g_presentationSerial.load(std::memory_order_acquire);
    if (serial == 0) {
        return false;
    }
    Matrix4 currentDelta{};
    if (!ReadShadowCorrection(source, raw, serial, currentDelta)) {
        return false;
    }
    corrected = MultiplyMatrices4(currentDelta, raw);
    if (!IsFinite(corrected)) {
        return false;
    }
    g_shadowMatrixAdjusted.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool BuildShadowCasterProxyList(std::uint64_t* sourceList,
                                std::uint64_t (&proxyList)[2]) {
    g_shadowCasterProxyCalls.fetch_add(1, std::memory_order_relaxed);
    if (!RuntimeTransformInterpolationEnabled() ||
        !g_interpolateShadowTransforms ||
        sourceList == nullptr) {
        return false;
    }
    const std::size_t count =
        static_cast<std::size_t>(sourceList[1] & 0x00FFFFFFULL);
    if (count == 0) {
        return false;
    }
    if (count > kShadowCasterProxyCapacity) {
        g_shadowCasterProxyCapacityMisses.fetch_add(
            1, std::memory_order_relaxed);
        return false;
    }
    const auto* sourceEntries = reinterpret_cast<const unsigned char*>(
        sourceList[0]);
    const std::size_t byteCount = count * kShadowCasterEntryStride;
    if (sourceEntries == nullptr) {
        return false;
    }

    ShadowCasterProxyStorage& storage = g_shadowCasterProxyStorage;
    bool anyCorrected = false;
    for (std::size_t index = 0; index < count; ++index) {
        const unsigned char* sourceEntry =
            sourceEntries + index * kShadowCasterEntryStride;
        const float* matrix = nullptr;
        memcpy(&matrix, sourceEntry + kShadowCasterMatrixPointerOffset,
               sizeof(matrix));
        storage.corrected[index] = 0;
        if (matrix != nullptr &&
            BuildShadowMatrix(matrix, storage.matrices[index])) {
            storage.corrected[index] = 1;
            anyCorrected = true;
        }
    }
    if (!anyCorrected) {
        return false;
    }

    memcpy(storage.entries.data(), sourceEntries, byteCount);
    for (std::size_t index = 0; index < count; ++index) {
        if (storage.corrected[index] == 0) {
            continue;
        }
        unsigned char* proxyEntry =
            storage.entries.data() + index * kShadowCasterEntryStride;
        const float* correctedMatrix = storage.matrices[index].values;
        memcpy(proxyEntry + kShadowCasterMatrixPointerOffset,
               &correctedMatrix, sizeof(correctedMatrix));
    }
    proxyList[0] = reinterpret_cast<std::uint64_t>(storage.entries.data());
    proxyList[1] = sourceList[1];
    g_shadowCasterProxyLists.fetch_add(1, std::memory_order_relaxed);
    return true;
}

extern "C" unsigned char __fastcall HookShadowCasterBuildA(
    void* state, void* parameter, std::uint64_t* casterList, float* origin,
    void* viewMatrix, float clipDistance) {
    ShadowCasterProxyStorage& storage = g_shadowCasterProxyStorage;
    if (storage.active) {
        return g_originalShadowCasterBuildA(
            state, parameter, casterList, origin, viewMatrix, clipDistance);
    }
    storage.active = true;
    std::uint64_t proxyList[2]{};
    std::uint64_t* selectedList =
        BuildShadowCasterProxyList(casterList, proxyList) ? proxyList
                                                          : casterList;
    const unsigned char result = g_originalShadowCasterBuildA(
        state, parameter, selectedList, origin, viewMatrix, clipDistance);
    storage.active = false;
    return result;
}

extern "C" unsigned char __fastcall HookShadowCasterBuildB(
    void* state, void* parameter, std::uint64_t* casterList, float* origin,
    void* viewMatrix, float clipDistance, std::uint32_t maskIndex,
    void* maskContext) {
    ShadowCasterProxyStorage& storage = g_shadowCasterProxyStorage;
    if (storage.active) {
        return g_originalShadowCasterBuildB(
            state, parameter, casterList, origin, viewMatrix, clipDistance,
            maskIndex, maskContext);
    }
    storage.active = true;
    std::uint64_t proxyList[2]{};
    std::uint64_t* selectedList =
        BuildShadowCasterProxyList(casterList, proxyList) ? proxyList
                                                          : casterList;
    const unsigned char result = g_originalShadowCasterBuildB(
        state, parameter, selectedList, origin, viewMatrix, clipDistance,
        maskIndex, maskContext);
    storage.active = false;
    return result;
}

struct WorldTrackReport {
    const void* renderModel = nullptr;
    const void* owner = nullptr;
    const void* modelAsset = nullptr;
    std::uintptr_t vtableRva = 0;
    std::uint64_t diagnosticId = 0;
    std::uint64_t firstSeenSerial = 0;
    std::uint64_t firstMotionSerial = 0;
    std::uint64_t lastMotionSerial = 0;
    std::uint64_t lastCorrectionSerial = 0;
    std::uint64_t motionDelta = 0;
    std::uint64_t correctionDelta = 0;
    std::uint64_t motionTotal = 0;
    std::uint64_t correctionTotal = 0;
    std::uint64_t discontinuities = 0;
    Vec3 origin{};
    bool reflected = false;
};

struct NonRigidTrackReport {
    const void* renderModel = nullptr;
    const void* owner = nullptr;
    std::uint64_t diagnosticId = 0;
    std::uint64_t firstSeenSerial = 0;
    std::uint64_t firstChangeSerial = 0;
    std::uint64_t lastChangeSerial = 0;
    std::uint64_t changeDelta = 0;
    std::uint64_t changeTotal = 0;
    bool currentRigid = false;
    bool previousRigid = false;
    Matrix4 current{};
};

struct AffineMatrixMetrics {
    double rowLength[3]{};
    double maximumRowDot = 0.0;
    double determinant = 0.0;
    double bottomError = 0.0;
};

AffineMatrixMetrics MeasureAffineMatrix(const Matrix4& matrix) {
    AffineMatrixMetrics metrics{};
    const auto rowDot = [&](int left, int right) {
        return static_cast<double>(matrix.values[left * 4]) *
                   matrix.values[right * 4] +
               static_cast<double>(matrix.values[left * 4 + 1]) *
                   matrix.values[right * 4 + 1] +
               static_cast<double>(matrix.values[left * 4 + 2]) *
                   matrix.values[right * 4 + 2];
    };
    for (int row = 0; row < 3; ++row) {
        metrics.rowLength[row] = std::sqrt(std::max(0.0, rowDot(row, row)));
    }
    metrics.maximumRowDot = std::max({std::abs(rowDot(0, 1)),
                                      std::abs(rowDot(0, 2)),
                                      std::abs(rowDot(1, 2))});
    metrics.determinant =
        matrix.values[0] * (matrix.values[5] * matrix.values[10] -
                            matrix.values[6] * matrix.values[9]) -
        matrix.values[1] * (matrix.values[4] * matrix.values[10] -
                            matrix.values[6] * matrix.values[8]) +
        matrix.values[2] * (matrix.values[4] * matrix.values[9] -
                            matrix.values[5] * matrix.values[8]);
    metrics.bottomError =
        std::max({std::abs(static_cast<double>(matrix.values[12])),
                  std::abs(static_cast<double>(matrix.values[13])),
                  std::abs(static_cast<double>(matrix.values[14])),
                  std::abs(static_cast<double>(matrix.values[15] - 1.0f))});
    return metrics;
}

std::size_t CollectWorldTrackReports(
    std::array<WorldTrackReport, kWorldTrackReportCapacity>& reports,
    std::size_t& pendingCount) {
    std::size_t reportCount = 0;
    pendingCount = 0;
    AcquireSRWLockExclusive(&g_worldTransformLock);
    for (const WorldTransformTrack& track : g_worldTransforms) {
        if (track.renderModel == nullptr) {
            continue;
        }
        if (track.motionSamples != track.reportedMotionSamples ||
            track.correctionBuilds != track.reportedCorrectionBuilds) {
            ++pendingCount;
        }
    }

    // Report moving-but-uncorrected tracks first, then reflected moving tracks,
    // then all other activity. This keeps the vehicle diagnostic visible even
    // in scenes with hundreds of animated models.
    for (int pass = 0; pass < 3 && reportCount < reports.size(); ++pass) {
        for (WorldTransformTrack& track : g_worldTransforms) {
            if (track.renderModel == nullptr) {
                continue;
            }
            const std::uint64_t motionDelta =
                track.motionSamples - track.reportedMotionSamples;
            const std::uint64_t correctionDelta =
                track.correctionBuilds - track.reportedCorrectionBuilds;
            if (motionDelta == 0 && correctionDelta == 0) {
                continue;
            }
            const bool uncorrectedMotion = motionDelta != 0 && correctionDelta == 0;
            const bool reflectedMotion = track.reflected && motionDelta != 0;
            if ((pass == 0 && !uncorrectedMotion) ||
                (pass == 1 && (uncorrectedMotion || !reflectedMotion)) ||
                (pass == 2 && (uncorrectedMotion || reflectedMotion))) {
                continue;
            }

            WorldTrackReport& report = reports[reportCount++];
            report.renderModel = track.renderModel;
            report.owner = track.owner;
            report.modelAsset = track.modelAsset;
            report.vtableRva = track.vtable >= g_executableBase ?
                track.vtable - g_executableBase : track.vtable;
            report.diagnosticId = track.diagnosticId;
            report.firstSeenSerial = track.firstSeenSerial;
            report.firstMotionSerial = track.firstMotionSerial;
            report.lastMotionSerial = track.lastMotionSerial;
            report.lastCorrectionSerial = track.lastCorrectionSerial;
            report.motionDelta = motionDelta;
            report.correctionDelta = correctionDelta;
            report.motionTotal = track.motionSamples;
            report.correctionTotal = track.correctionBuilds;
            report.discontinuities = track.discontinuities;
            report.origin = {track.current.values[3], track.current.values[7],
                             track.current.values[11]};
            report.reflected = track.reflected;
            track.reportedMotionSamples = track.motionSamples;
            track.reportedCorrectionBuilds = track.correctionBuilds;
            if (reportCount == reports.size()) {
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_worldTransformLock);
    return reportCount;
}

std::size_t CollectNonRigidTrackReports(
    std::array<NonRigidTrackReport, kNonRigidTrackReportCapacity>& reports,
    std::size_t& pendingCount) {
    std::size_t reportCount = 0;
    pendingCount = 0;
    AcquireSRWLockExclusive(&g_worldTransformLock);
    for (NonRigidWorldTrack& track : g_nonRigidWorldTracks) {
        if (track.renderModel == nullptr || track.changes == track.reportedChanges) {
            continue;
        }
        ++pendingCount;
        if (reportCount == reports.size()) {
            continue;
        }
        NonRigidTrackReport& report = reports[reportCount++];
        report.renderModel = track.renderModel;
        report.owner = track.owner;
        report.diagnosticId = track.diagnosticId;
        report.firstSeenSerial = track.firstSeenSerial;
        report.firstChangeSerial = track.firstChangeSerial;
        report.lastChangeSerial = track.lastChangeSerial;
        report.changeDelta = track.changes - track.reportedChanges;
        report.changeTotal = track.changes;
        report.currentRigid = track.currentRigid;
        report.previousRigid = track.previousRigid;
        report.current = track.current;
        track.reportedChanges = track.changes;
    }
    ReleaseSRWLockExclusive(&g_worldTransformLock);
    return reportCount;
}

void MaybeLogWorldTransformDiagnostics(const PresentationContext& context) {
    if ((!g_interpolateWorldTransforms &&
         !g_interpolateCinematicTransforms) || !context.valid) {
        return;
    }
    std::uint64_t next = g_nextWorldDiagnosticsSerial.load(std::memory_order_relaxed);
    if (context.serial < next ||
        !g_nextWorldDiagnosticsSerial.compare_exchange_strong(
            next, context.serial + 1200, std::memory_order_relaxed)) {
        return;
    }

    char observed[384]{};
    std::size_t offset = 0;
    for (const ObservedWorldVtable& observation : g_observedWorldVtables) {
        const std::uintptr_t rva = observation.rva.load(std::memory_order_relaxed);
        const std::uint64_t count = observation.count.load(std::memory_order_relaxed);
        if (rva == 0 || count == 0 || offset >= sizeof(observed)) {
            continue;
        }
        const int written = sprintf_s(
            observed + offset, sizeof(observed) - offset,
            "%s0x%llX:%llu", offset == 0 ? "" : ",",
            static_cast<unsigned long long>(rva),
            static_cast<unsigned long long>(count));
        if (written < 0) {
            break;
        }
        offset += static_cast<std::size_t>(written);
    }

    LogVerbose("World diagnostics frame=%llu: candidates=%llu, exactStatic=%llu, "
        "exactSkinned=%llu, "
        "eligible=%llu, supported=%llu, uniformScaled=%llu, "
        "reflected[supported=%llu moving=%llu adjusted=%llu], moving=%llu, "
        "tracks=%llu, pairs=%llu, "
        "adjusted=%llu(skinned=%llu), rejected[vtable=%llu depth=%llu owner=%llu "
        "nonRigid=%llu(current=%llu previous=%llu) discontinuity=%llu "
        "sameTime=%llu jump=%llu reflectionParity=%llu], capacityMiss=%llu "
        "nonRigidCapacityMiss=%llu, "
        "observedVtables=[%s].",
        static_cast<unsigned long long>(context.serial),
        static_cast<unsigned long long>(
            g_worldDiagnostics.candidates.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.exactStaticType.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.exactSkinnedType.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.eligible.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.rigid.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.uniformScaled.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.reflectedRigid.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.reflectedMoving.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.reflectedAdjusted.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.moving.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.tracksCreated.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.samplePairs.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldTransformAdjustedCount.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.skinnedAdjusted.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.vtableRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.depthHackRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.ownerRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.nonRigidRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.currentNonRigidRejected.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.previousNonRigidRejected.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.discontinuityRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.sameTimeMutationRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.jumpRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.reflectionParityRejected.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldTransformCapacityMissCount.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_nonRigidTrackCapacityMissCount.load(std::memory_order_relaxed)),
        observed);

    LogVerbose("World cinematic frame=%llu: eligible=%llu adjusted=%llu "
        "slowMotionCharacters=%llu.",
        static_cast<unsigned long long>(context.serial),
        static_cast<unsigned long long>(
            g_worldDiagnostics.cinematicEligible.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.cinematicAdjusted.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_worldDiagnostics.slowMotionCharacters.load(
                std::memory_order_relaxed)));

    const FirstPersonTransformDiagnostics& firstPerson =
        g_firstPersonTransformDiagnostics;
    LogVerbose("First-person transform frame=%llu: candidates=%llu tracks=%llu "
        "moving=%llu adjusted=%llu rejected[discontinuity=%llu sameTime=%llu "
        "jump=%llu] capacityMiss=%llu.",
        static_cast<unsigned long long>(context.serial),
        static_cast<unsigned long long>(
            firstPerson.candidates.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            firstPerson.tracksCreated.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            firstPerson.moving.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            firstPerson.adjusted.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            firstPerson.discontinuityRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            firstPerson.sameTimeMutationRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            firstPerson.jumpRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            firstPerson.capacityMiss.load(std::memory_order_relaxed)));

    if (g_interpolateShadowTransforms) {
        Log("Shadow transform frame=%llu: calls=%llu published=%llu "
            "matches[direct=%llu content=%llu ambiguous=%llu] adjusted=%llu "
            "cacheMiss=%llu unreadable=%llu "
            "proxy[calls=%llu lists=%llu capacityMiss=%llu] "
            "capacityMiss[pointer=%llu content=%llu].",
            static_cast<unsigned long long>(context.serial),
            static_cast<unsigned long long>(
                g_shadowMatrixCalls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowCorrectionPublications.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowMatrixDirectMatches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowMatrixContentMatches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowMatrixAmbiguousMatches.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowMatrixAdjusted.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowMatrixCacheMisses.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowMatrixUnreadable.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowCasterProxyCalls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowCasterProxyLists.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowCasterProxyCapacityMisses.load(
                    std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowCorrectionPointerCapacityMisses.load(
                    std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_shadowCorrectionContentCapacityMisses.load(
                    std::memory_order_relaxed)));
    }

    std::array<WorldTrackReport, kWorldTrackReportCapacity> reports{};
    std::size_t pendingCount = 0;
    const std::size_t reportCount = CollectWorldTrackReports(reports, pendingCount);
    for (std::size_t index = 0; index < reportCount; ++index) {
        const WorldTrackReport& report = reports[index];
        Log("World track frame=%llu id=%llu model=%p owner=%p asset=%p "
            "vtableRva=0x%llX "
            "reflected=%u "
            "delta[motion=%llu corrected=%llu] total[motion=%llu corrected=%llu] "
            "serial[first=%llu firstMotion=%llu lastMotion=%llu "
            "lastCorrection=%llu] discontinuities=%llu origin=(%.3f,%.3f,%.3f).",
            static_cast<unsigned long long>(context.serial),
            static_cast<unsigned long long>(report.diagnosticId),
            report.renderModel, report.owner, report.modelAsset,
            static_cast<unsigned long long>(report.vtableRva),
            report.reflected ? 1U : 0U,
            static_cast<unsigned long long>(report.motionDelta),
            static_cast<unsigned long long>(report.correctionDelta),
            static_cast<unsigned long long>(report.motionTotal),
            static_cast<unsigned long long>(report.correctionTotal),
            static_cast<unsigned long long>(report.firstSeenSerial),
            static_cast<unsigned long long>(report.firstMotionSerial),
            static_cast<unsigned long long>(report.lastMotionSerial),
            static_cast<unsigned long long>(report.lastCorrectionSerial),
            static_cast<unsigned long long>(report.discontinuities),
            report.origin.x, report.origin.y, report.origin.z);
    }
    if (pendingCount > reportCount) {
        Log("World track frame=%llu: reported %llu of %llu changed tracks; "
            "remaining tracks carry forward to the next diagnostic window.",
            static_cast<unsigned long long>(context.serial),
            static_cast<unsigned long long>(reportCount),
            static_cast<unsigned long long>(pendingCount));
    }

    std::array<NonRigidTrackReport, kNonRigidTrackReportCapacity>
        nonRigidReports{};
    std::size_t nonRigidPendingCount = 0;
    const std::size_t nonRigidReportCount =
        CollectNonRigidTrackReports(nonRigidReports, nonRigidPendingCount);
    for (std::size_t index = 0; index < nonRigidReportCount; ++index) {
        const NonRigidTrackReport& report = nonRigidReports[index];
        const AffineMatrixMetrics metrics = MeasureAffineMatrix(report.current);
        Log("Non-rigid world track frame=%llu id=%llu model=%p owner=%p "
            "deltaChanges=%llu totalChanges=%llu rigid[current=%u previous=%u] "
            "serial[first=%llu firstChange=%llu lastChange=%llu] "
            "origin=(%.3f,%.3f,%.3f) rowLength=(%.5f,%.5f,%.5f) "
            "maxRowDot=%.6f determinant=%.6f bottomError=%.6f.",
            static_cast<unsigned long long>(context.serial),
            static_cast<unsigned long long>(report.diagnosticId),
            report.renderModel, report.owner,
            static_cast<unsigned long long>(report.changeDelta),
            static_cast<unsigned long long>(report.changeTotal),
            report.currentRigid ? 1U : 0U, report.previousRigid ? 1U : 0U,
            static_cast<unsigned long long>(report.firstSeenSerial),
            static_cast<unsigned long long>(report.firstChangeSerial),
            static_cast<unsigned long long>(report.lastChangeSerial),
            static_cast<double>(report.current.values[3]),
            static_cast<double>(report.current.values[7]),
            static_cast<double>(report.current.values[11]),
            metrics.rowLength[0], metrics.rowLength[1], metrics.rowLength[2],
            metrics.maximumRowDot, metrics.determinant, metrics.bottomError);
    }
    if (nonRigidPendingCount > nonRigidReportCount) {
        Log("Non-rigid world track frame=%llu: reported %llu of %llu changed "
            "tracks; remaining tracks carry forward.",
            static_cast<unsigned long long>(context.serial),
            static_cast<unsigned long long>(nonRigidReportCount),
            static_cast<unsigned long long>(nonRigidPendingCount));
    }
}

// Change detection for joint palettes. Processes eight bytes per step (a
// joint is 48 bytes) instead of one; only equality of hashes is ever used.
std::uint64_t HashJointPalette(const d2_pose::JointMatrix* palette,
                               std::size_t jointCount) {
    static_assert(sizeof(d2_pose::JointMatrix) % sizeof(std::uint64_t) == 0,
                  "Joint palettes are hashed in 64-bit words");
    const auto* bytes = reinterpret_cast<const unsigned char*>(palette);
    const std::size_t wordCount =
        jointCount * sizeof(d2_pose::JointMatrix) / sizeof(std::uint64_t);
    std::uint64_t hash = 1469598103934665603ULL ^ jointCount;
    for (std::size_t index = 0; index < wordCount; ++index) {
        std::uint64_t word = 0;
        memcpy(&word, bytes + index * sizeof(word), sizeof(word));
        hash = (hash ^ word) * 0x9E3779B97F4A7C15ULL;
        hash ^= hash >> 29;
    }
    return hash;
}

// ---------------------------------------------------------------------------
// TeleportLog (Diagnostics, log only; hack audit item 10). idEntity::Teleport_r
// 0x87D200 (recursing over bound children, one call per entity) is recorded in
// a ring. Each pair the jump thresholds judge is checked against it: was the
// track's owner teleported between the pair's two samples? Every threshold
// hit and every teleport the thresholds let through is counted, and the first
// ones are logged, so the thresholds can be replaced by the engine's own event
// once every hit is covered. Behaviour is unchanged.
// ---------------------------------------------------------------------------
bool g_teleportLog = false;

struct TeleportEvent {
    std::atomic<std::uint64_t> serial{0};
    std::atomic<const void*> entity{nullptr};
    // [entity+0xF0]: the entity's idRenderModel*, which Teleport_r updates and
    // marks dirty in the same call (re-corpus notes/entity-render-model-link.md).
    std::atomic<const void*> model{nullptr};
    std::atomic<std::uint32_t> depth{0};
    std::atomic<std::uint32_t> matched{0};  // 1 world, 2 skeleton, 4 camera
};
constexpr std::size_t kTeleportRingSize = 1024;
std::array<TeleportEvent, kTeleportRingSize> g_teleportRing{};
std::atomic<std::uint64_t> g_teleportSerial{0};

struct TeleportLogCounters {
    std::atomic<std::uint64_t> teleports{0};
    std::atomic<std::uint64_t> rootTeleports{0};
    std::atomic<std::uint64_t> ringOverruns{0};
    // [0] world, [1] skeleton, [2] camera.
    std::atomic<std::uint64_t> jumpCovered[3]{};
    std::atomic<std::uint64_t> jumpUncovered[3]{};
    std::atomic<std::uint64_t> teleportUnderThreshold[3]{};
    std::atomic<std::uint64_t> teleportPairs[3]{};
    // World interval snaps by length in native ticks: <=12, <=60, more.
    std::atomic<std::uint64_t> intervalSnaps[3]{};
    std::atomic<std::uint64_t> intervalSnapsTeleported{0};
    std::atomic<std::uint64_t> unmatchedTeleports{0};
};
TeleportLogCounters g_teleportCounters;
std::atomic<int> g_teleportLogLines{0};
constexpr int kTeleportLogLineLimit = 300;

unsigned long long EntityTypeRva(const void* entity);
constexpr std::size_t kEntityRenderModelOffset = 0xF0;

// Game thread (Teleport_r entry). One writer per serial.
void RecordTeleport(const void* entity, int depth) {
    const std::uint64_t serial = g_teleportSerial.fetch_add(1, std::memory_order_acq_rel) + 1;
    TeleportEvent& slot = g_teleportRing[serial % kTeleportRingSize];
    const std::uint64_t evicted = slot.serial.load(std::memory_order_acquire);
    if (evicted != 0 && slot.matched.load(std::memory_order_relaxed) == 0) {
        g_teleportCounters.unmatchedTeleports.fetch_add(1, std::memory_order_relaxed);
    }
    slot.serial.store(0, std::memory_order_release);
    slot.entity.store(entity, std::memory_order_relaxed);
    const void* model = nullptr;
    if (IsReadableMemory(static_cast<const unsigned char*>(entity) + kEntityRenderModelOffset,
                         sizeof(model))) {
        memcpy(&model, static_cast<const unsigned char*>(entity) + kEntityRenderModelOffset,
               sizeof(model));
    }
    slot.model.store(model, std::memory_order_relaxed);
    slot.depth.store(static_cast<std::uint32_t>(depth), std::memory_order_relaxed);
    slot.matched.store(0, std::memory_order_relaxed);
    slot.serial.store(serial, std::memory_order_release);
    g_teleportCounters.teleports.fetch_add(1, std::memory_order_relaxed);
    if (depth == 0) {
        g_teleportCounters.rootTeleports.fetch_add(1, std::memory_order_relaxed);
    }
}

void LogTeleportCall(const void* entity, const float* position, int depth,
                     std::uintptr_t caller) {
    static std::atomic<int> playerLines{0};
    static std::atomic<int> otherLines{0};
    const bool player = entity == ReadPlayerEntity();
    // Spawn placement at a level start makes hundreds of calls before the
    // first present: other entities are logged only once frames are shown.
    if (!player && g_presentationSerial.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::atomic<int>& lines = player ? playerLines : otherLines;
    float before[3]{};
    float target[3]{};
    if (IsReadableMemory(static_cast<const unsigned char*>(entity) + 0x300, sizeof(before))) {
        memcpy(before, static_cast<const unsigned char*>(entity) + 0x300, sizeof(before));
    }
    if (position != nullptr) {
        memcpy(target, position, sizeof(target));
    }
    const double dx = target[0] - before[0];
    const double dy = target[1] - before[1];
    const double dz = target[2] - before[2];
    const double moved = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 40) {
        return;
    }
    Log("TeleportLog call: entity %p (type RVA 0x%llX), depth %d, moves %.1f to (%.1f %.1f %.1f), "
        "caller RVA 0x%llX, serial %llu, thread %lu.",
        entity, EntityTypeRva(entity), depth, moved, target[0], target[1], target[2],
        static_cast<unsigned long long>(caller >= g_executableBase ? caller - g_executableBase
                                                                   : 0),
        static_cast<unsigned long long>(g_presentationSerial.load(std::memory_order_relaxed)),
        static_cast<unsigned long>(GetCurrentThreadId()));
}

// True when `key` was teleported after serial `since`; advances `since` to
// the last published event. `kind` marks matched events (1 world and 2
// skeleton match the render model, 4 camera the player entity).
bool TeleportedSince(const void* key, std::uint64_t& since, std::uint32_t kind) {
    const bool byModel = kind != 4;
    const std::uint64_t now = g_teleportSerial.load(std::memory_order_acquire);
    if (now == since) {
        return false;
    }
    if (since > now) {  // never ahead; a fresh track starts at the current serial
        since = now;
        return false;
    }
    std::uint64_t first = since + 1;
    if (now - since > kTeleportRingSize) {
        first = now - kTeleportRingSize + 1;
        g_teleportCounters.ringOverruns.fetch_add(1, std::memory_order_relaxed);
    }
    bool hit = false;
    std::uint64_t checked = since;
    for (std::uint64_t serial = first; serial <= now; ++serial) {
        TeleportEvent& slot = g_teleportRing[serial % kTeleportRingSize];
        const std::uint64_t published = slot.serial.load(std::memory_order_acquire);
        if (published < serial) {
            break;  // still being written: look again next time
        }
        if (published == serial && key != nullptr &&
            (byModel ? slot.model.load(std::memory_order_relaxed)
                     : slot.entity.load(std::memory_order_relaxed)) == key) {
            hit = true;
            slot.matched.fetch_or(kind, std::memory_order_relaxed);
        }
        checked = serial;
    }
    since = checked;
    return hit;
}

std::uint64_t CurrentTeleportSerial() {
    return g_teleportSerial.load(std::memory_order_acquire);
}

unsigned long long EntityTypeRva(const void* entity) {
    if (entity == nullptr || !IsReadableMemory(entity, sizeof(std::uintptr_t))) {
        return 0;
    }
    std::uintptr_t vtable = 0;
    memcpy(&vtable, entity, sizeof(vtable));
    return vtable >= g_executableBase ? static_cast<unsigned long long>(vtable - g_executableBase)
                                      : 0;
}

// kind index 0 world, 1 skeleton, 2 camera.
void NoteTeleportCheck(int kind, const void* owner, const void* model, bool teleported,
                       bool jump, double distance, double angleDegrees, double scaleRatio) {
    static const char* const kNames[] = {"world", "skeleton", "camera"};
    if (teleported) {
        g_teleportCounters.teleportPairs[kind].fetch_add(1, std::memory_order_relaxed);
    }
    const char* verdict = nullptr;
    if (jump && teleported) {
        g_teleportCounters.jumpCovered[kind].fetch_add(1, std::memory_order_relaxed);
        verdict = "threshold hit, covered by Teleport";
    } else if (jump) {
        g_teleportCounters.jumpUncovered[kind].fetch_add(1, std::memory_order_relaxed);
        verdict = "threshold hit, NOT covered";
    } else if (teleported) {
        g_teleportCounters.teleportUnderThreshold[kind].fetch_add(1, std::memory_order_relaxed);
        verdict = "teleported but under the thresholds (blended)";
    }
    if (verdict == nullptr ||
        g_teleportLogLines.fetch_add(1, std::memory_order_relaxed) >= kTeleportLogLineLimit) {
        return;
    }
    Log("TeleportLog %s: %s; owner %p (type RVA 0x%llX) model %p, moved %.2f, turned %.1f deg, "
        "scale x%.3f (skeleton: joint count; camera: interval in ticks), serial %llu.",
        kNames[kind], verdict, owner, EntityTypeRva(owner), model, distance, angleDegrees,
        scaleRatio,
        static_cast<unsigned long long>(g_presentationSerial.load(std::memory_order_relaxed)));
}

void NoteWorldIntervalSnap(double interval, bool teleported) {
    const double ticks = interval / kNativeSimulationStep;
    const int bucket = ticks <= 12.5 ? 0 : ticks <= 60.5 ? 1 : 2;
    g_teleportCounters.intervalSnaps[bucket].fetch_add(1, std::memory_order_relaxed);
    if (teleported) {
        g_teleportCounters.intervalSnapsTeleported.fetch_add(1, std::memory_order_relaxed);
    }
}

void MaybeLogTeleportSummary(std::uint64_t serial) {
    static std::uint64_t lastSerial = 0;
    static std::uint64_t lastTeleports = ~0ULL;
    if (!g_teleportLog || serial < lastSerial + 300) {
        return;
    }
    lastSerial = serial;
    auto& c = g_teleportCounters;
    const auto get = [](const std::atomic<std::uint64_t>& value) {
        return static_cast<unsigned long long>(value.load(std::memory_order_relaxed));
    };
    const std::uint64_t teleports = c.teleports.load(std::memory_order_relaxed);
    const std::uint64_t hits = c.jumpCovered[0] + c.jumpUncovered[0] + c.jumpCovered[1] +
                               c.jumpUncovered[1] + c.jumpCovered[2] + c.jumpUncovered[2];
    static std::uint64_t lastHits = ~0ULL;
    if (teleports == lastTeleports && hits == lastHits) {
        return;
    }
    lastTeleports = teleports;
    lastHits = hits;
    Log("TeleportLog summary: %llu teleports (%llu root), unmatched by any model %llu, "
        "ring overruns %llu. Hits covered/uncovered, teleports under thresholds, teleported "
        "pairs: world %llu/%llu, %llu, %llu; skeleton %llu/%llu, %llu, %llu; camera "
        "%llu/%llu, %llu, %llu. World interval snaps (ticks <=12/<=60/more) %llu/%llu/%llu, "
        "teleported %llu.",
        get(c.teleports), get(c.rootTeleports), get(c.unmatchedTeleports), get(c.ringOverruns),
        get(c.jumpCovered[0]), get(c.jumpUncovered[0]), get(c.teleportUnderThreshold[0]),
        get(c.teleportPairs[0]), get(c.jumpCovered[1]), get(c.jumpUncovered[1]),
        get(c.teleportUnderThreshold[1]), get(c.teleportPairs[1]), get(c.jumpCovered[2]),
        get(c.jumpUncovered[2]), get(c.teleportUnderThreshold[2]), get(c.teleportPairs[2]),
        get(c.intervalSnaps[0]), get(c.intervalSnaps[1]), get(c.intervalSnaps[2]),
        get(c.intervalSnapsTeleported));
}

std::uint64_t g_cameraTeleportSince = 0;

bool JointPalettesAreContinuous(const d2_pose::JointMatrix* previous,
                                const d2_pose::JointMatrix* current,
                                std::size_t jointCount) {
    for (std::size_t index = 0; index < jointCount; ++index) {
        const double deltaX = static_cast<double>(current[index].values[3]) -
                              previous[index].values[3];
        const double deltaY = static_cast<double>(current[index].values[7]) -
                              previous[index].values[7];
        const double deltaZ = static_cast<double>(current[index].values[11]) -
                              previous[index].values[11];
        const double translationDistance =
            std::sqrt(deltaX * deltaX + deltaY * deltaY + deltaZ * deltaZ);
        if (!std::isfinite(translationDistance) ||
            translationDistance > kMaximumJointTranslationJump) {
            return false;
        }

        const d2_pose::Quaternion previousRotation =
            d2_pose::RotationToQuaternion(previous[index]);
        const d2_pose::Quaternion currentRotation =
            d2_pose::RotationToQuaternion(current[index]);
        const double dot = std::abs(
            previousRotation.w * currentRotation.w +
            previousRotation.x * currentRotation.x +
            previousRotation.y * currentRotation.y +
            previousRotation.z * currentRotation.z);
        const double angleDegrees =
            2.0 * std::acos(Clamp(dot, 0.0, 1.0)) * 180.0 / kPi;
        if (!std::isfinite(angleDegrees) ||
            angleDegrees > kMaximumJointRotationJumpDegrees) {
            return false;
        }
    }
    return true;
}

// TeleportLog: the largest joint translation and rotation change between two
// palettes, to say which limit a discontinuity tripped.
void MaxJointDelta(const d2_pose::JointMatrix* previous, const d2_pose::JointMatrix* current,
                   std::size_t jointCount, double& translation, double& angleDegrees) {
    translation = 0.0;
    angleDegrees = 0.0;
    for (std::size_t index = 0; index < jointCount; ++index) {
        const double dx = static_cast<double>(current[index].values[3]) - previous[index].values[3];
        const double dy = static_cast<double>(current[index].values[7]) - previous[index].values[7];
        const double dz =
            static_cast<double>(current[index].values[11]) - previous[index].values[11];
        const double distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        const d2_pose::Quaternion a = d2_pose::RotationToQuaternion(previous[index]);
        const d2_pose::Quaternion b = d2_pose::RotationToQuaternion(current[index]);
        const double dot = std::abs(a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z);
        const double angle = 2.0 * std::acos(Clamp(dot, 0.0, 1.0)) * 180.0 / kPi;
        translation = std::isfinite(distance) ? std::max(translation, distance) : 1.0e30;
        angleDegrees = std::isfinite(angle) ? std::max(angleDegrees, angle) : 1.0e30;
    }
}

std::size_t OwnerlessSkeletalHash(const void* renderModel,
                                  const void* modelAsset) {
    std::uintptr_t value = reinterpret_cast<std::uintptr_t>(renderModel) >> 4;
    value ^= (reinterpret_cast<std::uintptr_t>(modelAsset) >> 4) +
             static_cast<std::uintptr_t>(0x9E3779B97F4A7C15ULL) +
             (value << 6) + (value >> 2);
    return static_cast<std::size_t>(value) &
           (kOwnerlessSkeletalTrackCapacity - 1);
}

OwnerlessSkeletalTrack* FindOwnerlessSkeletalTrack(
    const void* renderModel, const void* modelAsset, std::uint64_t serial,
    bool allowCreate) {
    static_assert((kOwnerlessSkeletalTrackCapacity &
                   (kOwnerlessSkeletalTrackCapacity - 1)) == 0,
                  "Ownerless skeletal track capacity must be a power of two");
    const std::size_t start = OwnerlessSkeletalHash(renderModel, modelAsset);
    OwnerlessSkeletalTrack* reusable = nullptr;
    for (std::size_t probe = 0; probe < kOwnerlessSkeletalTrackProbeLimit;
         ++probe) {
        OwnerlessSkeletalTrack& track =
            g_ownerlessSkeletalTracks[(start + probe) &
                                      (kOwnerlessSkeletalTrackCapacity - 1)];
        if (track.renderModel == renderModel && track.modelAsset == modelAsset) {
            return &track;
        }
        if (track.renderModel == nullptr ||
            serial > track.lastSeenSerial + kWorldTransformStaleFrames) {
            if (reusable == nullptr) {
                reusable = &track;
            }
        }
    }
    if (!allowCreate) {
        return nullptr;
    }
    if (reusable == nullptr) {
        g_ownerlessSkeletalTrackCapacityMissCount.fetch_add(
            1, std::memory_order_relaxed);
        return nullptr;
    }
    *reusable = {};
    reusable->renderModel = renderModel;
    reusable->modelAsset = modelAsset;
    reusable->diagnosticId =
        g_nextSkeletalTrackId.fetch_add(1, std::memory_order_relaxed);
    reusable->firstSeenSerial = serial;
    reusable->lastSeenSerial = serial;
    return reusable;
}

void ObserveOwnerlessSkeletalModel(
    const void* renderModel, const void* modelAsset,
    const d2_pose::JointMatrix* palette, std::uint32_t jointCount,
    std::uint32_t paddedJointCount, signed char pending,
    const PresentationContext& context) {
    AcquireSkeletalObservationLock();
    OwnerlessSkeletalTrack* track = FindOwnerlessSkeletalTrack(
        renderModel, modelAsset, context.serial, false);
    if (track == nullptr) {
        track = FindOwnerlessSkeletalTrack(renderModel, modelAsset,
                                           context.serial, true);
    }
    if (track == nullptr) {
        ReleaseSRWLockExclusive(&g_skeletalObservationLock);
        return;
    }
    track->lastSeenSerial = context.serial;
    track->cpuPalette = palette;
    track->jointCount = jointCount;
    track->paddedJointCount = paddedJointCount;
    track->pending = pending;
    if (track->samples != 0 &&
        context.simulationTime <= track->simulationTime + kTimeEpsilon) {
        ReleaseSRWLockExclusive(&g_skeletalObservationLock);
        return;
    }

    const std::uint64_t checksum = HashJointPalette(palette, jointCount);
    bool paletteRigid = true;
    std::uint32_t firstNonRigidJoint =
        std::numeric_limits<std::uint32_t>::max();
    for (std::uint32_t index = 0; index < jointCount; ++index) {
        if (!d2_pose::IsRigid(palette[index])) {
            paletteRigid = false;
            firstNonRigidJoint = index;
            break;
        }
    }
    const bool changed = track->samples != 0 && checksum != track->checksum;
    track->simulationTime = context.simulationTime;
    track->checksum = checksum;
    track->lastPaletteRigid = paletteRigid;
    track->firstNonRigidJoint = firstNonRigidJoint;
    track->rootTranslation[0] = palette[0].values[3];
    track->rootTranslation[1] = palette[0].values[7];
    track->rootTranslation[2] = palette[0].values[11];
    ++track->samples;
    if (paletteRigid) {
        ++track->rigidSamples;
    }
    if (changed) {
        if (track->changes == 0) {
            track->firstChangeSerial = context.serial;
        }
        track->lastChangeSerial = context.serial;
        ++track->changes;
    }
    ReleaseSRWLockExclusive(&g_skeletalObservationLock);
}

void MeasureNonRigidJoint(const d2_pose::JointMatrix& matrix,
                          SkeletalObservationTrack& track,
                          std::uint32_t jointIndex) {
    track.firstNonRigidJoint = jointIndex;
    const auto dotRows = [&](int left, int right) {
        return static_cast<double>(matrix.values[left * 4]) *
                   matrix.values[right * 4] +
               static_cast<double>(matrix.values[left * 4 + 1]) *
                   matrix.values[right * 4 + 1] +
               static_cast<double>(matrix.values[left * 4 + 2]) *
                   matrix.values[right * 4 + 2];
    };
    for (int row = 0; row < 3; ++row) {
        track.nonRigidRowLength[row] =
            std::sqrt(std::max(0.0, dotRows(row, row)));
    }
    track.nonRigidMaximumRowDot = std::max(
        std::abs(dotRows(0, 1)),
        std::max(std::abs(dotRows(0, 2)), std::abs(dotRows(1, 2))));
    track.nonRigidDeterminant =
        matrix.values[0] * (matrix.values[5] * matrix.values[10] -
                            matrix.values[6] * matrix.values[9]) -
        matrix.values[1] * (matrix.values[4] * matrix.values[10] -
                            matrix.values[6] * matrix.values[8]) +
        matrix.values[2] * (matrix.values[4] * matrix.values[9] -
                            matrix.values[5] * matrix.values[8]);
}

std::size_t SkeletalObservationHash(const void* renderModel, const void* owner) {
    std::uintptr_t value = reinterpret_cast<std::uintptr_t>(renderModel) >> 4;
    value ^= (reinterpret_cast<std::uintptr_t>(owner) >> 4) +
             static_cast<std::uintptr_t>(0x9E3779B97F4A7C15ULL) +
             (value << 6) + (value >> 2);
    return static_cast<std::size_t>(value) & (kSkeletalTrackCapacity - 1);
}

SkeletalObservationTrack* FindSkeletalObservationTrack(
    const void* renderModel, const void* owner, std::uint64_t serial,
    bool allowCreate) {
    const std::size_t start = SkeletalObservationHash(renderModel, owner);
    SkeletalObservationTrack* reusable = nullptr;
    for (std::size_t probe = 0; probe < kSkeletalTrackProbeLimit; ++probe) {
        SkeletalObservationTrack& track =
            g_skeletalObservationTracks[(start + probe) &
                                        (kSkeletalTrackCapacity - 1)];
        if (track.renderModel == renderModel && track.owner == owner) {
            return &track;
        }
        if (track.renderModel == nullptr ||
            serial > track.lastSeenSerial + kWorldTransformStaleFrames) {
            if (reusable == nullptr) {
                reusable = &track;
            }
        }
    }
    if (!allowCreate) {
        return nullptr;
    }
    if (reusable == nullptr) {
        g_skeletalTrackCapacityMissCount.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    *reusable = {};
    reusable->renderModel = renderModel;
    reusable->owner = owner;
    reusable->diagnosticId =
        g_nextSkeletalTrackId.fetch_add(1, std::memory_order_relaxed);
    reusable->firstSeenSerial = serial;
    reusable->lastSeenSerial = serial;
    g_skeletalDiagnostics.tracksCreated.fetch_add(1, std::memory_order_relaxed);
    return reusable;
}

constexpr std::size_t kPaletteRigidityCacheSize = 2048;

struct PaletteRigidityCacheEntry {
    const void* palette = nullptr;
    std::uint64_t checksum = 0;
    std::uint32_t jointCount = 0;
    std::uint32_t firstNonRigidJoint = 0;
    bool rigid = false;
};

SRWLOCK g_paletteRigidityLock = SRWLOCK_INIT;
std::array<PaletteRigidityCacheEntry, kPaletteRigidityCacheSize> g_paletteRigidity{};

bool PaletteIsRigid(const d2_pose::JointMatrix* palette, std::uint32_t jointCount,
                    std::uint64_t checksum, std::uint32_t& firstNonRigidJoint) {
    const std::size_t slot =
        (static_cast<std::size_t>(reinterpret_cast<std::uintptr_t>(palette) >> 4) ^
         static_cast<std::size_t>(checksum)) & (kPaletteRigidityCacheSize - 1);
    AcquireSRWLockShared(&g_paletteRigidityLock);
    const PaletteRigidityCacheEntry cached = g_paletteRigidity[slot];
    ReleaseSRWLockShared(&g_paletteRigidityLock);
    if (cached.palette == palette && cached.checksum == checksum &&
        cached.jointCount == jointCount) {
        firstNonRigidJoint = cached.firstNonRigidJoint;
        return cached.rigid;
    }
    bool rigid = true;
    firstNonRigidJoint = std::numeric_limits<std::uint32_t>::max();
    for (std::uint32_t index = 0; index < jointCount; ++index) {
        if (!d2_pose::IsRigid(palette[index])) {
            rigid = false;
            firstNonRigidJoint = index;
            break;
        }
    }
    AcquireSRWLockExclusive(&g_paletteRigidityLock);
    g_paletteRigidity[slot] = {palette, checksum, jointCount, firstNonRigidJoint, rigid};
    ReleaseSRWLockExclusive(&g_paletteRigidityLock);
    return rigid;
}

bool PrepareSkeletalPose(
    void* renderModel,
    std::array<d2_pose::JointMatrix, kMaximumJointCount>& output,
    SkeletalPreparedUpload& prepared) {
    g_skeletalDiagnostics.calls.fetch_add(1, std::memory_order_relaxed);
    if (renderModel == nullptr) {
        g_skeletalDiagnostics.layoutRejected.fetch_add(1,
                                                       std::memory_order_relaxed);
        return false;
    }

    std::uintptr_t vtable = 0;
    memcpy(&vtable, renderModel, sizeof(vtable));
    if (vtable != g_executableBase + g_layout->skinnedModelVtable.rva) {
        return false;
    }
    g_skeletalDiagnostics.exactSkinnedType.fetch_add(1,
                                                     std::memory_order_relaxed);

    const auto* bytes = static_cast<const unsigned char*>(renderModel);
    float depthHack = 0.0f;
    memcpy(&depthHack, bytes + kRenderModelDepthHackOffset, sizeof(depthHack));
    const bool firstPerson = std::isfinite(depthHack) && depthHack > 0.0f &&
                             depthHack < 100.0f;
    const bool world = std::isfinite(depthHack) &&
                       std::abs(depthHack) <= 1.0e-6f;
    if (firstPerson) {
        if (!g_interpolateFirstPersonSkeletons) {
            g_skeletalDiagnostics.firstPersonDisabled.fetch_add(
                1, std::memory_order_relaxed);
            return false;
        }
    } else if (!world) {
        g_skeletalDiagnostics.depthHackRejected.fetch_add(
            1, std::memory_order_relaxed);
        return false;
    }

    const void* owner = nullptr;
    const void* modelAsset = nullptr;
    const d2_pose::JointMatrix* palette = nullptr;
    std::uint32_t jointCount = 0;
    std::uint32_t packedPaddedJointCount = 0;
    signed char pending = 0;
    memcpy(&owner, bytes + kRenderModelOwnerOffset, sizeof(owner));
    memcpy(&modelAsset, bytes + kSkinnedModelAssetOffset, sizeof(modelAsset));
    memcpy(&palette, bytes + kSkinnedPoseCpuListOffset, sizeof(palette));
    memcpy(&jointCount, bytes + kSkinnedTrueJointCountOffset,
           sizeof(jointCount));
    memcpy(&packedPaddedJointCount, bytes + kSkinnedPosePaddedCountOffset,
           sizeof(packedPaddedJointCount));
    memcpy(&pending, bytes + kSkinnedPosePendingOffset, sizeof(pending));
    const std::uint32_t paddedJointCount =
        packedPaddedJointCount & 0x00FFFFFFU;
    const std::uint32_t expectedPaddedJointCount =
        (jointCount + 7U) & ~7U;
    const std::size_t paletteBytes =
        static_cast<std::size_t>(paddedJointCount) *
        sizeof(d2_pose::JointMatrix);
    if (modelAsset == nullptr ||
        modelAsset == nullptr || palette == nullptr ||
        jointCount == 0 ||
        jointCount > kMaximumJointCount ||
        paddedJointCount != expectedPaddedJointCount ||
        paddedJointCount > kMaximumJointCount ||
        palette == nullptr) {
        g_skeletalDiagnostics.layoutRejected.fetch_add(1,
                                                       std::memory_order_relaxed);
        return false;
    }

    const bool ownerReadable =
        owner != nullptr;
    const void* trackOwner = owner;
    bool cinematic = false;
    if (!ownerReadable) {
        if (!firstPerson) {
            if (!g_interpolateCinematicSkeletons ||
                jointCount > OwnerlessSkinnedJointLimit()) {
                PresentationContext ownerlessContext{};
                if (ReadPresentationContext(ownerlessContext)) {
                    ObserveOwnerlessSkeletalModel(
                        renderModel, modelAsset, palette, jointCount,
                        paddedJointCount, pending, ownerlessContext);
                }
                g_skeletalDiagnostics.ownerRejected.fetch_add(
                    1, std::memory_order_relaxed);
                return false;
            }
            // Small exact-skinned cinematic attachments, and during slow motion
            // full characters, may be renderer-owned and omit the ordinary
            // world entity owner. Keep this separate from WorldSkeletons, use
            // the validated model asset as the second identity component, and
            // retain all palette/layout guards.
            trackOwner = modelAsset;
            cinematic = true;
            g_skeletalDiagnostics.cinematicEligible.fetch_add(
                1, std::memory_order_relaxed);
            if (jointCount > kMaximumCinematicJointCount) {
                g_skeletalDiagnostics.slowMotionCharacters.fetch_add(
                    1, std::memory_order_relaxed);
            }
        } else {
            // Depth-hacked viewmodels are renderer-owned and may not expose the
            // world-entity owner used by ordinary skinned models. The validated
            // model asset is stable enough to complete the per-render-model key;
            // asset/palette/count changes still reset the history below.
            trackOwner = modelAsset;
            g_skeletalDiagnostics.firstPersonOwnerFallback.fetch_add(
                1, std::memory_order_relaxed);
        }
    } else if (world && !g_interpolateWorldSkeletons) {
        return false;
    }
    if (firstPerson) {
        g_skeletalDiagnostics.firstPersonEligible.fetch_add(
            1, std::memory_order_relaxed);
    } else if (!cinematic) {
        g_skeletalDiagnostics.worldEligible.fetch_add(
            1, std::memory_order_relaxed);
    }
    if (pending > 0) {
        g_skeletalDiagnostics.pendingSamples.fetch_add(
            1, std::memory_order_relaxed);
    }

    PresentationContext context{};
    if (!ReadPresentationContext(context)) {
        return false;
    }

    const std::uint64_t checksum = HashJointPalette(palette, jointCount);
    std::uint32_t firstNonRigidJoint = 0;
    const bool paletteRigid =
        PaletteIsRigid(palette, jointCount, checksum, firstNonRigidJoint);

    AcquireSkeletalObservationLock();
    SkeletalObservationTrack* track = FindSkeletalObservationTrack(
        renderModel, trackOwner, context.serial, false);
    if (track == nullptr) {
        track = FindSkeletalObservationTrack(renderModel, trackOwner,
                                             context.serial, true);
    }
    if (track == nullptr) {
        ReleaseSRWLockExclusive(&g_skeletalObservationLock);
        return false;
    }

    if ((track->samples != 0 &&
         (track->firstPerson != firstPerson ||
          track->cinematic != cinematic)) ||
        (track->modelAsset != nullptr && track->modelAsset != modelAsset) ||
        (track->cpuPalette != nullptr && track->cpuPalette != palette) ||
        (track->jointCount != 0 && track->jointCount != jointCount) ||
        (track->paddedJointCount != 0 &&
         track->paddedJointCount != paddedJointCount)) {
        const std::uint64_t diagnosticId =
            g_nextSkeletalTrackId.fetch_add(1, std::memory_order_relaxed);
        *track = {};
        track->renderModel = renderModel;
        track->owner = trackOwner;
        track->diagnosticId = diagnosticId;
        track->firstSeenSerial = context.serial;
        g_skeletalDiagnostics.tracksCreated.fetch_add(1,
                                                      std::memory_order_relaxed);
    }
    track->lastSeenSerial = context.serial;
    track->firstPerson = firstPerson;
    track->cinematic = cinematic;
    track->modelAsset = modelAsset;
    track->cpuPalette = palette;
    track->jointCount = jointCount;
    track->paddedJointCount = paddedJointCount;
    track->rootTranslation[0] = palette[0].values[3];
    track->rootTranslation[1] = palette[0].values[7];
    track->rootTranslation[2] = palette[0].values[11];
    track->lastPaletteRigid = paletteRigid;
    if (!paletteRigid) {
        MeasureNonRigidJoint(palette[firstNonRigidJoint], *track,
                             firstNonRigidJoint);
    }

    const bool firstSample = track->samples == 0;
    const bool laterTime = firstSample ||
        context.simulationTime > track->simulationTime + kTimeEpsilon;
    if (laterTime) {
        const bool changed = !firstSample && checksum != track->checksum;
        const double interval = context.simulationTime - track->simulationTime;
        if (g_teleportLog) {
            if (firstSample) {
                track->teleportSince = CurrentTeleportSerial();
            } else {
                const bool teleported =
                    TeleportedSince(renderModel, track->teleportSince, 2);
                if (paletteRigid && track->hasSnapshot && changed && interval > kTimeEpsilon) {
                    const bool jump = !JointPalettesAreContinuous(
                        track->currentPalette.data(), palette, jointCount);
                    double moved = 0.0;
                    double turned = 0.0;
                    if (jump || teleported) {
                        MaxJointDelta(track->currentPalette.data(), palette, jointCount, moved,
                                      turned);
                    }
                    NoteTeleportCheck(1, track->owner, renderModel, teleported, jump, moved,
                                      turned, static_cast<double>(jointCount));
                } else if (teleported) {
                    g_teleportCounters.teleportPairs[1].fetch_add(1, std::memory_order_relaxed);
                }
            }
        }

        if (paletteRigid && !track->hasSnapshot) {
            memcpy(track->currentPalette.data(), palette, paletteBytes);
            memcpy(track->previousPalette.data(), palette, paletteBytes);
            track->previousTime = context.simulationTime;
            track->simulationTime = context.simulationTime;
            track->hasSnapshot = true;
            track->hasPair = false;
        } else if (paletteRigid && track->hasSnapshot && !firstSample &&
                   interval > kTimeEpsilon &&
                   interval <= kMaximumSkeletalStateInterval * context.intervalScale &&
                   (!changed || JointPalettesAreContinuous(
                       track->currentPalette.data(), palette, jointCount))) {
            track->previousTime = track->simulationTime;
            track->simulationTime = context.simulationTime;
            if (changed) {
                memcpy(track->previousPalette.data(),
                       track->currentPalette.data(), paletteBytes);
                memcpy(track->currentPalette.data(), palette, paletteBytes);
                track->hasPair = true;
                g_skeletalDiagnostics.samplePairs.fetch_add(
                    1, std::memory_order_relaxed);
                (firstPerson ? g_skeletalDiagnostics.firstPersonSamplePairs
                             : g_skeletalDiagnostics.worldSamplePairs)
                    .fetch_add(1, std::memory_order_relaxed);
                if (cinematic) {
                    g_skeletalDiagnostics.cinematicSamplePairs.fetch_add(
                        1, std::memory_order_relaxed);
                }
            } else {
                track->hasPair = false;
            }
        } else {
            track->hasPair = false;
            track->hasSnapshot = paletteRigid;
            track->previousTime = context.simulationTime;
            track->simulationTime = context.simulationTime;
            if (paletteRigid) {
                memcpy(track->currentPalette.data(), palette, paletteBytes);
                memcpy(track->previousPalette.data(), palette, paletteBytes);
            }
            if (!firstSample) {
                g_skeletalDiagnostics.discontinuityRejected.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        track->checksum = checksum;
        ++track->samples;
        if (paletteRigid) {
            ++track->rigidSamples;
        }
        if (changed) {
            if (track->changes == 0) {
                track->firstChangeSerial = context.serial;
            }
            track->lastChangeSerial = context.serial;
            ++track->changes;
        }
        g_skeletalDiagnostics.timeSamples.fetch_add(1,
                                                    std::memory_order_relaxed);
        if (changed) {
            g_skeletalDiagnostics.changedSamples.fetch_add(
                1, std::memory_order_relaxed);
        }
        if (paletteRigid) {
            g_skeletalDiagnostics.rigidPalettes.fetch_add(
                1, std::memory_order_relaxed);
        } else {
            g_skeletalDiagnostics.nonRigidPalettes.fetch_add(
                1, std::memory_order_relaxed);
        }
    } else if (context.simulationTime <
               track->simulationTime - kTimeEpsilon) {
        track->checksum = checksum;
        track->hasPair = false;
        track->hasSnapshot = paletteRigid;
        track->previousTime = context.simulationTime;
        track->simulationTime = context.simulationTime;
        if (paletteRigid) {
            memcpy(track->currentPalette.data(), palette, paletteBytes);
            memcpy(track->previousPalette.data(), palette, paletteBytes);
        }
        g_skeletalDiagnostics.discontinuityRejected.fetch_add(
            1, std::memory_order_relaxed);
    } else if (checksum != track->checksum) {
        track->checksum = checksum;
        track->hasPair = false;
        track->hasSnapshot = paletteRigid;
        track->previousTime = context.simulationTime;
        track->simulationTime = context.simulationTime;
        if (paletteRigid) {
            memcpy(track->currentPalette.data(), palette, paletteBytes);
            memcpy(track->previousPalette.data(), palette, paletteBytes);
        }
        g_skeletalDiagnostics.sameTimeChanges.fetch_add(
            1, std::memory_order_relaxed);
    }

    bool adjusted = false;
    const double pairInterval = track->simulationTime - track->previousTime;
    if (paletteRigid && track->hasPair &&
        (!track->hasPresentedOutput ||
         track->lastPresentedSerial != context.serial) &&
        pairInterval > kTimeEpsilon &&
        pairInterval <= kMaximumSkeletalStateInterval * context.intervalScale) {
        const double alpha =
            PresentBehindActive(context.intervalScale)
                ? PresentBehindAlpha(context.scaledTime - context.presentDelay, track->previousTime,
                                     track->simulationTime)
                : Clamp((context.scaledTime - track->previousTime) / pairInterval,
                        kMinimumAlpha, kMaximumAlpha);
        memcpy(output.data(), palette, paletteBytes);
        // Both stored palettes were accepted as rigid when they were sampled.
        adjusted = d2_pose::InterpolateJointPalettes(
            track->previousPalette.data(), track->currentPalette.data(),
            jointCount, alpha, output.data(), false);
        if (adjusted) {
            prepared.renderModel = renderModel;
            prepared.owner = trackOwner;
            prepared.diagnosticId = track->diagnosticId;
            prepared.presentationSerial = context.serial;
            prepared.outputChecksum = HashJointPalette(output.data(), jointCount);
            prepared.alpha = alpha;
            prepared.firstPerson = firstPerson;
            if (firstPerson) {
                NoteSlowMotionHandsOutput(renderModel, output.data(), jointCount, alpha);
            }
            prepared.cinematic = cinematic;
            g_skeletalDiagnostics.preparedUploads.fetch_add(
                1, std::memory_order_relaxed);
            (firstPerson ? g_skeletalDiagnostics.firstPersonPreparedUploads
                         : g_skeletalDiagnostics.worldPreparedUploads)
                .fetch_add(1, std::memory_order_relaxed);
            if (cinematic) {
                g_skeletalDiagnostics.cinematicPreparedUploads.fetch_add(
                    1, std::memory_order_relaxed);
            }
        } else {
            track->hasPair = false;
            g_skeletalDiagnostics.interpolationRejected.fetch_add(
                1, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockExclusive(&g_skeletalObservationLock);
    return adjusted;
}

void RecordSkeletalUpload(const SkeletalPreparedUpload& prepared) {
    g_skeletalDiagnostics.adjustedUploads.fetch_add(1,
                                                     std::memory_order_relaxed);
    if (prepared.firstPerson) {
        g_skeletalDiagnostics.firstPersonAdjustedUploads.fetch_add(
            1, std::memory_order_relaxed);
        g_firstPersonSkeletalAdjustedCount.fetch_add(1,
                                                      std::memory_order_relaxed);
    } else {
        g_skeletalDiagnostics.worldAdjustedUploads.fetch_add(
            1, std::memory_order_relaxed);
        g_worldSkeletalAdjustedCount.fetch_add(1, std::memory_order_relaxed);
        if (prepared.cinematic) {
            g_skeletalDiagnostics.cinematicAdjustedUploads.fetch_add(
                1, std::memory_order_relaxed);
        }
    }

    AcquireSkeletalObservationLock();
    SkeletalObservationTrack* track = FindSkeletalObservationTrack(
        prepared.renderModel, prepared.owner, prepared.presentationSerial,
        false);
    if (track == nullptr || track->diagnosticId != prepared.diagnosticId) {
        ReleaseSRWLockExclusive(&g_skeletalObservationLock);
        return;
    }

    ++track->interpolationBuilds;
    if (track->hasPresentedOutput &&
        track->lastPresentedSerial == prepared.presentationSerial) {
        g_skeletalDiagnostics.sameFrameUploads.fetch_add(
            1, std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&g_skeletalObservationLock);
        return;
    }

    g_skeletalDiagnostics.adjustedFrames.fetch_add(1,
                                                    std::memory_order_relaxed);
    if (prepared.firstPerson) {
        g_skeletalDiagnostics.firstPersonAdjustedFrames.fetch_add(
            1, std::memory_order_relaxed);
    } else if (prepared.cinematic) {
        g_skeletalDiagnostics.cinematicAdjustedFrames.fetch_add(
            1, std::memory_order_relaxed);
    }
    if (track->hasPresentedOutput) {
        if (prepared.outputChecksum == track->lastPresentedChecksum) {
            g_skeletalDiagnostics.repeatedOutputs.fetch_add(
                1, std::memory_order_relaxed);
            if (prepared.firstPerson) {
                g_skeletalDiagnostics.firstPersonRepeatedOutputs.fetch_add(
                    1, std::memory_order_relaxed);
            }
        } else {
            g_skeletalDiagnostics.changedOutputs.fetch_add(
                1, std::memory_order_relaxed);
            if (prepared.firstPerson) {
                g_skeletalDiagnostics.firstPersonChangedOutputs.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        const std::uint64_t gap =
            prepared.presentationSerial - track->lastPresentedSerial;
        if (gap == 1) {
            g_skeletalDiagnostics.uploadGapOne.fetch_add(
                1, std::memory_order_relaxed);
            if (prepared.firstPerson) {
                g_skeletalDiagnostics.firstPersonUploadGapOne.fetch_add(
                    1, std::memory_order_relaxed);
            }
        } else if (gap == 2) {
            g_skeletalDiagnostics.uploadGapTwo.fetch_add(
                1, std::memory_order_relaxed);
            if (prepared.firstPerson) {
                g_skeletalDiagnostics.firstPersonUploadGapTwo.fetch_add(
                    1, std::memory_order_relaxed);
            }
        } else {
            g_skeletalDiagnostics.uploadGapMore.fetch_add(
                1, std::memory_order_relaxed);
            if (prepared.firstPerson) {
                g_skeletalDiagnostics.firstPersonUploadGapMore.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
    }

    std::size_t alphaBucket = 0;
    if (prepared.alpha > 0.0) {
        alphaBucket = prepared.alpha <= 0.5 ? 1 :
                      prepared.alpha <= 1.0 ? 2 :
                      prepared.alpha <= 1.5 ? 3 : 4;
    }
    g_skeletalDiagnostics.alphaBuckets[alphaBucket].fetch_add(
        1, std::memory_order_relaxed);
    track->hasPresentedOutput = true;
    track->lastPresentedSerial = prepared.presentationSerial;
    track->lastPresentedChecksum = prepared.outputChecksum;
    ReleaseSRWLockExclusive(&g_skeletalObservationLock);
}

struct SkeletalTrackReport {
    const void* renderModel = nullptr;
    const void* owner = nullptr;
    const void* modelAsset = nullptr;
    const void* cpuPalette = nullptr;
    std::uint64_t diagnosticId = 0;
    std::uint64_t firstSeenSerial = 0;
    std::uint64_t firstChangeSerial = 0;
    std::uint64_t lastChangeSerial = 0;
    std::uint64_t sampleDelta = 0;
    std::uint64_t changeDelta = 0;
    std::uint64_t sampleTotal = 0;
    std::uint64_t changeTotal = 0;
    std::uint64_t rigidSamples = 0;
    std::uint64_t interpolationDelta = 0;
    std::uint64_t interpolationTotal = 0;
    std::uint32_t jointCount = 0;
    std::uint32_t paddedJointCount = 0;
    float rootTranslation[3]{};
    std::uint32_t firstNonRigidJoint = 0;
    double nonRigidRowLength[3]{};
    double nonRigidMaximumRowDot = 0.0;
    double nonRigidDeterminant = 0.0;
    bool lastPaletteRigid = false;
    bool firstPerson = false;
    bool cinematic = false;
};

std::size_t CollectSkeletalTrackReports(
    std::array<SkeletalTrackReport, kSkeletalTrackReportCapacity>& reports,
    std::size_t& pendingCount) {
    std::size_t reportCount = 0;
    pendingCount = 0;
    AcquireSRWLockExclusive(&g_skeletalObservationLock);
    for (SkeletalObservationTrack& track : g_skeletalObservationTracks) {
        if (track.renderModel == nullptr ||
            (track.samples == track.reportedSamples &&
             track.changes == track.reportedChanges &&
             track.interpolationBuilds ==
                 track.reportedInterpolationBuilds)) {
            continue;
        }
        ++pendingCount;
        if (reportCount >= reports.size()) {
            continue;
        }
        SkeletalTrackReport& report = reports[reportCount++];
        report.renderModel = track.renderModel;
        report.owner = track.owner;
        report.modelAsset = track.modelAsset;
        report.cpuPalette = track.cpuPalette;
        report.diagnosticId = track.diagnosticId;
        report.firstSeenSerial = track.firstSeenSerial;
        report.firstChangeSerial = track.firstChangeSerial;
        report.lastChangeSerial = track.lastChangeSerial;
        report.sampleDelta = track.samples - track.reportedSamples;
        report.changeDelta = track.changes - track.reportedChanges;
        report.sampleTotal = track.samples;
        report.changeTotal = track.changes;
        report.rigidSamples = track.rigidSamples;
        report.interpolationDelta =
            track.interpolationBuilds - track.reportedInterpolationBuilds;
        report.interpolationTotal = track.interpolationBuilds;
        report.jointCount = track.jointCount;
        report.paddedJointCount = track.paddedJointCount;
        memcpy(report.rootTranslation, track.rootTranslation,
               sizeof(report.rootTranslation));
        report.firstNonRigidJoint = track.firstNonRigidJoint;
        memcpy(report.nonRigidRowLength, track.nonRigidRowLength,
               sizeof(report.nonRigidRowLength));
        report.nonRigidMaximumRowDot = track.nonRigidMaximumRowDot;
        report.nonRigidDeterminant = track.nonRigidDeterminant;
        report.lastPaletteRigid = track.lastPaletteRigid;
        report.firstPerson = track.firstPerson;
        report.cinematic = track.cinematic;
        track.reportedSamples = track.samples;
        track.reportedChanges = track.changes;
        track.reportedInterpolationBuilds = track.interpolationBuilds;
    }
    ReleaseSRWLockExclusive(&g_skeletalObservationLock);
    return reportCount;
}

struct OwnerlessSkeletalReport {
    const void* renderModel = nullptr;
    const void* modelAsset = nullptr;
    const void* cpuPalette = nullptr;
    std::uint64_t diagnosticId = 0;
    std::uint64_t firstSeenSerial = 0;
    std::uint64_t firstChangeSerial = 0;
    std::uint64_t lastChangeSerial = 0;
    std::uint64_t sampleDelta = 0;
    std::uint64_t changeDelta = 0;
    std::uint64_t sampleTotal = 0;
    std::uint64_t changeTotal = 0;
    std::uint64_t rigidSamples = 0;
    std::uint32_t jointCount = 0;
    std::uint32_t paddedJointCount = 0;
    std::uint32_t firstNonRigidJoint = 0;
    float rootTranslation[3]{};
    signed char pending = 0;
    bool lastPaletteRigid = false;
};

std::size_t CollectOwnerlessSkeletalReports(
    std::array<OwnerlessSkeletalReport,
               kOwnerlessSkeletalTrackReportCapacity>& reports,
    std::size_t& pendingCount) {
    std::size_t reportCount = 0;
    pendingCount = 0;
    AcquireSRWLockExclusive(&g_skeletalObservationLock);
    for (const OwnerlessSkeletalTrack& track : g_ownerlessSkeletalTracks) {
        if (track.renderModel != nullptr &&
            (track.samples != track.reportedSamples ||
             track.changes != track.reportedChanges)) {
            ++pendingCount;
        }
    }
    // Moving palettes first; static ownerless models are useful only after all
    // changing candidates have been attributed.
    for (int pass = 0; pass < 2 && reportCount < reports.size(); ++pass) {
        for (OwnerlessSkeletalTrack& track : g_ownerlessSkeletalTracks) {
            if (track.renderModel == nullptr) {
                continue;
            }
            const std::uint64_t sampleDelta =
                track.samples - track.reportedSamples;
            const std::uint64_t changeDelta =
                track.changes - track.reportedChanges;
            if (sampleDelta == 0 && changeDelta == 0) {
                continue;
            }
            const bool changed = changeDelta != 0;
            if ((pass == 0) != changed) {
                continue;
            }
            OwnerlessSkeletalReport& report = reports[reportCount++];
            report.renderModel = track.renderModel;
            report.modelAsset = track.modelAsset;
            report.cpuPalette = track.cpuPalette;
            report.diagnosticId = track.diagnosticId;
            report.firstSeenSerial = track.firstSeenSerial;
            report.firstChangeSerial = track.firstChangeSerial;
            report.lastChangeSerial = track.lastChangeSerial;
            report.sampleDelta = sampleDelta;
            report.changeDelta = changeDelta;
            report.sampleTotal = track.samples;
            report.changeTotal = track.changes;
            report.rigidSamples = track.rigidSamples;
            report.jointCount = track.jointCount;
            report.paddedJointCount = track.paddedJointCount;
            report.firstNonRigidJoint = track.firstNonRigidJoint;
            memcpy(report.rootTranslation, track.rootTranslation,
                   sizeof(report.rootTranslation));
            report.pending = track.pending;
            report.lastPaletteRigid = track.lastPaletteRigid;
            track.reportedSamples = track.samples;
            track.reportedChanges = track.changes;
            if (reportCount == reports.size()) {
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_skeletalObservationLock);
    return reportCount;
}

void MaybeLogSkeletalDiagnostics(const PresentationContext& context) {
    if ((!g_interpolateWorldSkeletons &&
         !g_interpolateFirstPersonSkeletons &&
         !g_interpolateCinematicSkeletons) || !context.valid) {
        return;
    }
    std::uint64_t next =
        g_nextSkeletalDiagnosticsSerial.load(std::memory_order_relaxed);
    if (context.serial < next ||
        !g_nextSkeletalDiagnosticsSerial.compare_exchange_strong(
            next, context.serial + 1200, std::memory_order_relaxed)) {
        return;
    }

    LogVerbose("Skeletal diagnostics frame=%llu: calls=%llu exactSkinned=%llu "
        "eligible[world=%llu firstPerson=%llu] pending=%llu "
        "timeSamples=%llu changed=%llu "
        "palettes[rigid=%llu nonRigid=%llu] tracks=%llu pairs=%llu "
        "upload[prepared=%llu adjusted=%llu forced=%llu skipped=%llu "
        "forceFailed=%llu frames=%llu "
        "sameFrame=%llu changed=%llu repeated=%llu gap1=%llu gap2=%llu "
        "gapMore=%llu alpha=%llu/%llu/%llu/%llu/%llu] "
        "discontinuity=%llu interpolationRejected=%llu "
        "rejected[firstPersonDisabled=%llu depthHack=%llu owner=%llu "
        "layout=%llu sameTime=%llu] ownerFallback[firstPerson=%llu] "
        "capacityMiss=%llu.",
        static_cast<unsigned long long>(context.serial),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.calls.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.exactSkinnedType.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.worldEligible.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonEligible.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.pendingSamples.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.timeSamples.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.changedSamples.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.rigidPalettes.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.nonRigidPalettes.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.tracksCreated.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.samplePairs.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.preparedUploads.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.adjustedUploads.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.forcedUploads.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.preparedWithoutUpload.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.forcedUploadFailures.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.adjustedFrames.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.sameFrameUploads.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.changedOutputs.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.repeatedOutputs.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.uploadGapOne.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.uploadGapTwo.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.uploadGapMore.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.alphaBuckets[0].load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.alphaBuckets[1].load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.alphaBuckets[2].load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.alphaBuckets[3].load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.alphaBuckets[4].load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.discontinuityRejected.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.interpolationRejected.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonDisabled.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.depthHackRejected.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.ownerRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.layoutRejected.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.sameTimeChanges.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonOwnerFallback.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalTrackCapacityMissCount.load(std::memory_order_relaxed)));

    LogVerbose("Skeletal scope frame=%llu: pairs[world=%llu firstPerson=%llu] "
        "prepared[world=%llu firstPerson=%llu] "
        "adjusted[world=%llu firstPerson=%llu] "
        "forced[world=%llu firstPerson=%llu] "
        "firstPersonOutput[frames=%llu changed=%llu repeated=%llu "
        "gap1=%llu gap2=%llu gapMore=%llu].",
        static_cast<unsigned long long>(context.serial),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.worldSamplePairs.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonSamplePairs.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.worldPreparedUploads.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonPreparedUploads.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.worldAdjustedUploads.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonAdjustedUploads.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.worldForcedUploads.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonForcedUploads.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonAdjustedFrames.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonChangedOutputs.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonRepeatedOutputs.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonUploadGapOne.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonUploadGapTwo.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.firstPersonUploadGapMore.load(
                std::memory_order_relaxed)));

    LogVerbose("Skeletal cinematic frame=%llu: eligible=%llu pairs=%llu "
        "prepared=%llu adjusted=%llu forced=%llu frames=%llu "
        "slowMotionCharacters=%llu.",
        static_cast<unsigned long long>(context.serial),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.cinematicEligible.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.cinematicSamplePairs.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.cinematicPreparedUploads.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.cinematicAdjustedUploads.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.cinematicForcedUploads.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.cinematicAdjustedFrames.load(
                std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_skeletalDiagnostics.slowMotionCharacters.load(
                std::memory_order_relaxed)));

    std::array<SkeletalTrackReport, kSkeletalTrackReportCapacity> reports{};
    std::size_t pendingCount = 0;
    const std::size_t reportCount =
        CollectSkeletalTrackReports(reports, pendingCount);
    for (std::size_t index = 0; index < reportCount; ++index) {
        const SkeletalTrackReport& report = reports[index];
        LogVerbose("Skeletal track frame=%llu scope=%s id=%llu model=%p ownerKey=%p "
            "asset=%p "
            "palette=%p joints=%u padded=%u delta[samples=%llu changes=%llu] "
            "interpolated[delta=%llu total=%llu] "
            "total[samples=%llu changes=%llu rigid=%llu] "
            "serial[first=%llu firstChange=%llu lastChange=%llu] "
            "root=(%.3f,%.3f,%.3f) rigid=%u nonRigid[joint=%u "
            "rowLength=(%.5f,%.5f,%.5f) maxRowDot=%.6f det=%.6f].",
            static_cast<unsigned long long>(context.serial),
            report.firstPerson ? "firstPerson" :
            report.cinematic ? "cinematic" : "world",
            static_cast<unsigned long long>(report.diagnosticId),
            report.renderModel, report.owner, report.modelAsset,
            report.cpuPalette, report.jointCount, report.paddedJointCount,
            static_cast<unsigned long long>(report.sampleDelta),
            static_cast<unsigned long long>(report.changeDelta),
            static_cast<unsigned long long>(report.interpolationDelta),
            static_cast<unsigned long long>(report.interpolationTotal),
            static_cast<unsigned long long>(report.sampleTotal),
            static_cast<unsigned long long>(report.changeTotal),
            static_cast<unsigned long long>(report.rigidSamples),
            static_cast<unsigned long long>(report.firstSeenSerial),
            static_cast<unsigned long long>(report.firstChangeSerial),
            static_cast<unsigned long long>(report.lastChangeSerial),
            report.rootTranslation[0], report.rootTranslation[1],
            report.rootTranslation[2], report.lastPaletteRigid ? 1U : 0U,
            report.firstNonRigidJoint,
            report.nonRigidRowLength[0], report.nonRigidRowLength[1],
            report.nonRigidRowLength[2], report.nonRigidMaximumRowDot,
            report.nonRigidDeterminant);
    }
    if (pendingCount > reportCount) {
        LogVerbose("Skeletal track frame=%llu: reported %llu of %llu changed tracks; "
            "remaining tracks carry forward.",
            static_cast<unsigned long long>(context.serial),
            static_cast<unsigned long long>(reportCount),
            static_cast<unsigned long long>(pendingCount));
    }

    std::array<OwnerlessSkeletalReport,
               kOwnerlessSkeletalTrackReportCapacity> ownerlessReports{};
    std::size_t ownerlessPendingCount = 0;
    const std::size_t ownerlessReportCount =
        CollectOwnerlessSkeletalReports(ownerlessReports,
                                        ownerlessPendingCount);
    for (std::size_t index = 0; index < ownerlessReportCount; ++index) {
        const OwnerlessSkeletalReport& report = ownerlessReports[index];
        Log("Ownerless skeletal track frame=%llu id=%llu model=%p asset=%p "
            "palette=%p joints=%u padded=%u pending=%d "
            "delta[samples=%llu changes=%llu] "
            "total[samples=%llu changes=%llu rigid=%llu] "
            "serial[first=%llu firstChange=%llu lastChange=%llu] "
            "root=(%.3f,%.3f,%.3f) rigid=%u firstNonRigidJoint=%u.",
            static_cast<unsigned long long>(context.serial),
            static_cast<unsigned long long>(report.diagnosticId),
            report.renderModel, report.modelAsset, report.cpuPalette,
            report.jointCount, report.paddedJointCount,
            static_cast<int>(report.pending),
            static_cast<unsigned long long>(report.sampleDelta),
            static_cast<unsigned long long>(report.changeDelta),
            static_cast<unsigned long long>(report.sampleTotal),
            static_cast<unsigned long long>(report.changeTotal),
            static_cast<unsigned long long>(report.rigidSamples),
            static_cast<unsigned long long>(report.firstSeenSerial),
            static_cast<unsigned long long>(report.firstChangeSerial),
            static_cast<unsigned long long>(report.lastChangeSerial),
            report.rootTranslation[0], report.rootTranslation[1],
            report.rootTranslation[2], report.lastPaletteRigid ? 1U : 0U,
            report.firstNonRigidJoint);
    }
    if (ownerlessPendingCount > ownerlessReportCount) {
        Log("Ownerless skeletal track frame=%llu: reported %llu of %llu "
            "changed tracks; remaining tracks carry forward. capacityMiss=%llu.",
            static_cast<unsigned long long>(context.serial),
            static_cast<unsigned long long>(ownerlessReportCount),
            static_cast<unsigned long long>(ownerlessPendingCount),
            static_cast<unsigned long long>(
                g_ownerlessSkeletalTrackCapacityMissCount.load(
                    std::memory_order_relaxed)));
    }
}

bool CorrectWorldRenderModelClone(unsigned char* object,
                                  const WorldMatrixCorrection& correction) {
    return CorrectMatrixSet(object,
                            kRenderModelMatrixOffset,
                            kRenderModelInverseMatrixOffset,
                            kRenderModelViewMatrixOffset,
                            kRenderModelMvpMatrixOffset,
                            correction.currentDelta,
                            correction.currentInverseDelta) &&
           CorrectMatrixSet(object,
                            kRenderModelPreviousMatrixOffset,
                            kRenderModelPreviousInverseMatrixOffset,
                            kRenderModelPreviousViewMatrixOffset,
                            kRenderModelPreviousMvpMatrixOffset,
                            correction.previousDelta,
                            correction.previousInverseDelta);
}

std::uint64_t ReadPerformanceCounter() {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(counter.QuadPart);
}

void CallOriginalRenderModelGpuCopy(void* state, void* renderContext,
                                    float parameter, void* drawSurface) {
    if (!g_enableInterpolationAbProbe) {
        g_originalRenderModelGpuCopy(state, renderContext, parameter, drawSurface);
        return;
    }
    const std::uint64_t start = ReadPerformanceCounter();
    g_originalRenderModelGpuCopy(state, renderContext, parameter, drawSurface);
    g_abRenderModelOriginalTicks.fetch_add(ReadPerformanceCounter() - start,
                                           std::memory_order_relaxed);
}

std::uint64_t CallOriginalSkinnedPoseUpload(void* renderModel,
                                            void* renderContext) {
    if (!g_enableInterpolationAbProbe) {
        return g_originalSkinnedPoseUpload(renderModel, renderContext);
    }
    const std::uint64_t start = ReadPerformanceCounter();
    const std::uint64_t result =
        g_originalSkinnedPoseUpload(renderModel, renderContext);
    g_abSkeletalOriginalTicks.fetch_add(ReadPerformanceCounter() - start,
                                        std::memory_order_relaxed);
    return result;
}

void HookRenderModelGpuCopyBody(
    void* state, void* renderContext, float parameter, void* drawSurface) {
    if (g_enableInterpolationAbProbe) {
        g_abRenderModelHookCalls.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_sourceLevelInstalled) {
        ObserveSourceLevelRendererCall();
    }
    // Source mode corrects first-person models after the render-world flush.
    const bool firstPersonHandsEnabled =
        RuntimeFirstPersonHandsEnabled() && !SourceHandsSelected();
    // The source-level layer already wrote presentation matrices into the
    // render models; the per-draw world path would treat them as raw input.
    const bool transformInterpolationEnabled =
        RuntimeTransformInterpolationEnabled() &&
        (g_interpolateWorldTransforms || g_interpolateCinematicTransforms) &&
        !SourceLevelWritesSelected();
    if ((!firstPersonHandsEnabled && !transformInterpolationEnabled) ||
        g_renderModelGpuCopyTrampoline == nullptr ||
        drawSurface == nullptr) {
        CallOriginalRenderModelGpuCopy(state, renderContext, parameter, drawSurface);
        return;
    }

    void* renderModel = nullptr;
    memcpy(&renderModel, static_cast<unsigned char*>(drawSurface) + 8, sizeof(renderModel));
    if (renderModel == nullptr) {
        CallOriginalRenderModelGpuCopy(state, renderContext, parameter, drawSurface);
        return;
    }

    std::uintptr_t renderModelVtable = 0;
    memcpy(&renderModelVtable, renderModel, sizeof(renderModelVtable));
    const bool exactSkinned =
        renderModelVtable == g_executableBase + g_layout->skinnedModelVtable.rva;
    bool correctedFirstPerson = false;
    bool firstPersonMoving = false;
    std::uint64_t correctionSerial = 0;
    RenderCorrectionState firstPersonCorrection{};
    WorldMatrixCorrection worldCorrection{};
    bool hasCorrection = false;

    if (firstPersonHandsEnabled && IsPlayerDepthHackObject(renderModel)) {
        if (ReadRenderCorrection(firstPersonCorrection)) {
            hasCorrection = true;
            correctedFirstPerson = true;
            correctionSerial = firstPersonCorrection.serial;
            // Follow the hand palettes: interpolate attachments only while the
            // first-person skeletal layer runs, so the two never disagree.
            PresentationContext context{};
            firstPersonMoving = g_interpolateFirstPersonSkeletons &&
                RuntimeSkeletalInterpolationEnabled() &&
                ReadPresentationContext(context) &&
                BuildFirstPersonCorrection(renderModel, renderModelVtable,
                                           firstPersonCorrection, context,
                                           worldCorrection);
        }
    } else if (transformInterpolationEnabled) {
        PresentationContext context{};
        if (ReadPresentationContext(context) &&
            BuildWorldTransformCorrection(renderModel, context,
                                          worldCorrection)) {
            hasCorrection = true;
            correctionSerial = worldCorrection.presentationSerial;
        }
    }

    if (!hasCorrection) {
        CallOriginalRenderModelGpuCopy(state, renderContext, parameter, drawSurface);
        return;
    }

    const std::size_t renderModelCloneSize =
        exactSkinned ? kSkinnedModelSize : kRenderModelSize;
    if (renderModel == nullptr) {
        CallOriginalRenderModelGpuCopy(state, renderContext, parameter,
                                     drawSurface);
        return;
    }
    alignas(16) unsigned char renderModelClone[kSkinnedModelSize];
    memcpy(renderModelClone, renderModel, renderModelCloneSize);
    const bool corrected = correctedFirstPerson && !firstPersonMoving
        ? CorrectRenderModelClone(renderModelClone, firstPersonCorrection)
        : CorrectWorldRenderModelClone(renderModelClone, worldCorrection);
    if (!corrected) {
        CallOriginalRenderModelGpuCopy(state, renderContext, parameter,
                                     drawSurface);
        return;
    }
    if (!correctedFirstPerson) {
        PublishShadowCorrection(renderModel, worldCorrection);
    }

    alignas(16) unsigned char drawSurfaceProxy[16]{};
    memcpy(drawSurfaceProxy, drawSurface, sizeof(drawSurfaceProxy));
    void* renderModelClonePointer = renderModelClone;
    memcpy(drawSurfaceProxy + 8, &renderModelClonePointer, sizeof(renderModelClonePointer));
    CallOriginalRenderModelGpuCopy(state, renderContext, parameter, drawSurfaceProxy);

    // The original function caches the source pointer in its renderer-local state.
    // Keep that cache tied to the real model rather than this stack-only clone.
    memcpy(state, &renderModel, sizeof(renderModel));

    if (correctedFirstPerson) {
        if (g_enableInterpolationAbProbe) {
            g_abFirstPersonRootCorrections.fetch_add(
                1, std::memory_order_relaxed);
        }
        int expected = 0;
        if (g_firstPersonRenderState.compare_exchange_strong(expected, 1)) {
            Log("Applied first-person correction at the renderer GPU-parameter boundary "
                "(camera serial %llu).",
                static_cast<unsigned long long>(correctionSerial));
        }
        expected = 0;
        if (firstPersonMoving &&
            g_firstPersonTransformRenderState.compare_exchange_strong(expected, 1)) {
            Log("Applied first-person transform interpolation to a model moving "
                "relative to the camera (presentation serial %llu).",
                static_cast<unsigned long long>(worldCorrection.presentationSerial));
        }
    } else {
        g_worldTransformAdjustedCount.fetch_add(1, std::memory_order_relaxed);
        if (exactSkinned) {
            g_worldDiagnostics.skinnedAdjusted.fetch_add(
                1, std::memory_order_relaxed);
        }
        int expected = 0;
        if (g_worldTransformRenderState.compare_exchange_strong(expected, 1)) {
            Log("Applied experimental world-transform interpolation at the renderer "
                "GPU-parameter boundary (presentation serial %llu).",
                static_cast<unsigned long long>(correctionSerial));
        }
    }
}

void CompareUploadWithExport(const void* renderModel, std::uint64_t outputChecksum);
void NoteUploadedPalette(const void* renderModel, const void* rows, bool uploaded,
                         bool interpolated);

bool SkinnedPoseUploaded(std::uint64_t result) {
    return g_layout->skinnedPoseUploadReturnsByte ? (result & 0xFFU) != 0
                                                  : result != 0;
}

// The engine's own upload of the CPU pose (+0x1FF8), noted for the export.
std::uint64_t UploadCpuPalette(void* renderModel, void* renderContext) {
    const std::uint64_t result = CallOriginalSkinnedPoseUpload(renderModel, renderContext);
    const void* cpu = nullptr;
    memcpy(&cpu, static_cast<const unsigned char*>(renderModel) + kSkinnedPoseCpuListOffset,
           sizeof(cpu));
    NoteUploadedPalette(renderModel, cpu, SkinnedPoseUploaded(result), false);
    return result;
}

std::uint64_t HookSkinnedPoseUploadBody(
    void* renderModel, void* renderContext) {
    if (g_enableInterpolationAbProbe) {
        g_abSkeletalHookCalls.fetch_add(1, std::memory_order_relaxed);
    }
    if (!RuntimeSkeletalInterpolationEnabled() ||
        (!g_interpolateWorldSkeletons &&
         !g_interpolateFirstPersonSkeletons &&
         !g_interpolateCinematicSkeletons) ||
        g_skinnedPoseUploadTrampoline == nullptr) {
        return UploadCpuPalette(renderModel, renderContext);
    }

    // PrepareSkeletalPose initializes every byte that can be consumed when it
    // succeeds; avoid zeroing this 12 KiB buffer on every rejected hook call.
    std::array<d2_pose::JointMatrix, kMaximumJointCount> interpolatedPalette;
    SkeletalPreparedUpload prepared{};
    if (PrepareSkeletalPose(renderModel, interpolatedPalette, prepared)) {
        auto* bytes = static_cast<unsigned char*>(renderModel);
        void* sourcePalette = nullptr;
        memcpy(&sourcePalette, bytes + kSkinnedPoseCpuListOffset,
               sizeof(sourcePalette));
        void* replacementPalette = interpolatedPalette.data();
        memcpy(bytes + kSkinnedPoseCpuListOffset, &replacementPalette,
               sizeof(replacementPalette));
        unsigned char savedUploadFlags = 0;
        signed char savedPending = 0;
        memcpy(&savedUploadFlags, bytes + kSkinnedPoseUploadFlagsOffset,
               sizeof(savedUploadFlags));
        memcpy(&savedPending, bytes + kSkinnedPosePendingOffset,
               sizeof(savedPending));

        std::uint64_t result =
            CallOriginalSkinnedPoseUpload(renderModel, renderContext);
        bool forced = false;
        if (!SkinnedPoseUploaded(result)) {
            // The native path commonly consumes its two pending uploads on
            // alternating presentation frames. For a valid moving pair, map
            // only the currently selected buffer once on the intervening
            // frame. Restore the engine-owned scheduler bytes immediately.
            const unsigned char forcedUploadFlags =
                static_cast<unsigned char>(savedUploadFlags & ~0x06U);
            const signed char forcedPending = 1;
            memcpy(bytes + kSkinnedPoseUploadFlagsOffset, &forcedUploadFlags,
                   sizeof(forcedUploadFlags));
            memcpy(bytes + kSkinnedPosePendingOffset, &forcedPending,
                   sizeof(forcedPending));
            result = CallOriginalSkinnedPoseUpload(renderModel, renderContext);
            memcpy(bytes + kSkinnedPoseUploadFlagsOffset, &savedUploadFlags,
                   sizeof(savedUploadFlags));
            memcpy(bytes + kSkinnedPosePendingOffset, &savedPending,
                   sizeof(savedPending));
            forced = SkinnedPoseUploaded(result);
        }
        memcpy(bytes + kSkinnedPoseCpuListOffset, &sourcePalette,
               sizeof(sourcePalette));
        NoteUploadedPalette(renderModel, interpolatedPalette.data(),
                            SkinnedPoseUploaded(result), true);

        if (SkinnedPoseUploaded(result)) {
            RecordSkeletalUpload(prepared);
            CompareUploadWithExport(renderModel, prepared.outputChecksum);
            if (forced) {
                g_skeletalDiagnostics.forcedUploads.fetch_add(
                    1, std::memory_order_relaxed);
                (prepared.firstPerson
                     ? g_skeletalDiagnostics.firstPersonForcedUploads
                     : g_skeletalDiagnostics.worldForcedUploads)
                    .fetch_add(1, std::memory_order_relaxed);
                if (prepared.cinematic) {
                    g_skeletalDiagnostics.cinematicForcedUploads.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
            if (prepared.firstPerson) {
                int expected = 0;
                if (g_firstPersonSkeletalRenderState.compare_exchange_strong(
                        expected, 1)) {
                    Log("Applied experimental first-person skeletal "
                        "interpolation at the renderer palette-upload boundary; "
                        "the hand-root correction remains independent.");
                }
            } else {
                int expected = 0;
                if (g_worldSkeletalRenderState.compare_exchange_strong(expected,
                                                                        1)) {
                    Log("Applied experimental %s skeletal interpolation at "
                        "the renderer palette-upload boundary.",
                        prepared.cinematic ? "cinematic" : "world");
                }
            }
        } else {
            g_skeletalDiagnostics.preparedWithoutUpload.fetch_add(
                1, std::memory_order_relaxed);
            g_skeletalDiagnostics.forcedUploadFailures.fetch_add(
                1, std::memory_order_relaxed);
        }
        return result;
    }
    return UploadCpuPalette(renderModel, renderContext);
}

extern "C" void __fastcall HookRenderModelGpuCopy(
    void* state, void* renderContext, float parameter, void* drawSurface) {
    if (!g_enableInterpolationAbProbe) {
        HookRenderModelGpuCopyBody(state, renderContext, parameter, drawSurface);
        return;
    }
    const std::uint64_t start = ReadPerformanceCounter();
    HookRenderModelGpuCopyBody(state, renderContext, parameter, drawSurface);
    g_abRenderModelHookTicks.fetch_add(ReadPerformanceCounter() - start,
                                       std::memory_order_relaxed);
}

extern "C" std::uint64_t __fastcall HookSkinnedPoseUpload(
    void* renderModel, void* renderContext) {
    if (!g_enableInterpolationAbProbe) {
        return HookSkinnedPoseUploadBody(renderModel, renderContext);
    }
    const std::uint64_t start = ReadPerformanceCounter();
    const std::uint64_t result =
        HookSkinnedPoseUploadBody(renderModel, renderContext);
    g_abSkeletalHookTicks.fetch_add(ReadPerformanceCounter() - start,
                                    std::memory_order_relaxed);
    return result;
}

bool InitializeTelemetry() {
    wchar_t name[96]{};
    swprintf_s(name, L"Local\\D2HighFpsFixTelemetry-%lu", GetCurrentProcessId());
    g_telemetryMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                            PAGE_READWRITE, 0,
                                            sizeof(SharedTelemetry), name);
    if (g_telemetryMapping == nullptr) {
        Log("Unable to create the camera telemetry mapping (Win32 %lu).", GetLastError());
        return false;
    }
    g_telemetry = static_cast<SharedTelemetry*>(
        MapViewOfFile(g_telemetryMapping, FILE_MAP_WRITE, 0, 0, sizeof(SharedTelemetry)));
    if (g_telemetry == nullptr) {
        Log("Unable to map the camera telemetry block (Win32 %lu).", GetLastError());
        CloseHandle(g_telemetryMapping);
        g_telemetryMapping = nullptr;
        return false;
    }
    ZeroMemory(g_telemetry, sizeof(*g_telemetry));
    g_telemetry->version = 1;
    g_telemetry->size = sizeof(SharedTelemetry);
    return true;
}

void PublishTelemetry(const void* source, const void* destination) {
    if (g_telemetry == nullptr) {
        return;
    }

    const Transform raw = ReadTransform(source);
    const Transform output = ReadTransform(destination);
    double scaledTime = std::numeric_limits<double>::quiet_NaN();
    double simulationTime = std::numeric_limits<double>::quiet_NaN();
    auto* game = *reinterpret_cast<unsigned char**>(g_executableBase + g_layout->gamePointerRva);
    if (game != nullptr && *reinterpret_cast<std::uintptr_t*>(game) ==
                               g_executableBase + g_layout->gameVtable.rva) {
        unsigned char* clock = game + kClockOffset;
        memcpy(&scaledTime, clock + kScaledTimeOffset, sizeof(scaledTime));
        memcpy(&simulationTime, clock + kSimulationTimeOffset, sizeof(simulationTime));
    }

    const bool applied = memcmp(&raw.origin, &output.origin, sizeof(raw.origin)) != 0 ||
                         memcmp(raw.axis, output.axis, sizeof(raw.axis)) != 0;
    InterlockedIncrement64(&g_telemetry->sequence);
    MemoryBarrier();
    g_telemetry->enabled = g_enabled.load(std::memory_order_relaxed) ? 1U : 0U;
    g_telemetry->applied = applied ? 1U : 0U;
    g_telemetry->scaledTime = scaledTime;
    g_telemetry->simulationTime = simulationTime;
    g_telemetry->alpha = g_lastAlpha;
    for (int index = 0; index < 3; ++index) {
        const double rawValue = index == 0 ? raw.origin.x :
                                index == 1 ? raw.origin.y : raw.origin.z;
        const double outputValue = index == 0 ? output.origin.x :
                                   index == 1 ? output.origin.y : output.origin.z;
        g_telemetry->rawOrigin[index] = static_cast<float>(rawValue);
        g_telemetry->outputOrigin[index] = static_cast<float>(outputValue);
    }
    memcpy(g_telemetry->rawAxis, raw.axis, sizeof(raw.axis));
    memcpy(g_telemetry->outputAxis, output.axis, sizeof(output.axis));
    MemoryBarrier();
    InterlockedIncrement64(&g_telemetry->sequence);
}

void PublishPresentationContext() {
    PresentationContext context{};
    auto* game = *reinterpret_cast<unsigned char**>(g_executableBase + g_layout->gamePointerRva);
    if (game != nullptr && *reinterpret_cast<std::uintptr_t*>(game) ==
                               g_executableBase + g_layout->gameVtable.rva) {
        unsigned char* clock = game + kClockOffset;
        memcpy(&context.scaledTime, clock + kScaledTimeOffset, sizeof(context.scaledTime));
        memcpy(&context.simulationTime, clock + kSimulationTimeOffset,
               sizeof(context.simulationTime));
        context.intervalScale = SampleIntervalScale();
        context.valid = std::isfinite(context.scaledTime) &&
                        std::isfinite(context.simulationTime);
        if (context.valid) {
            UpdatePresentDelay(g_presentDelayState, context);
        }
    }

    AcquireSRWLockExclusive(&g_presentationContextLock);
    context.serial = g_presentationContext.serial + 1;
    g_presentationContext = context;
    ReleaseSRWLockExclusive(&g_presentationContextLock);
    g_presentationSerial.store(context.serial, std::memory_order_release);
    MaybeLogWorldTransformDiagnostics(context);
    MaybeLogSkeletalDiagnostics(context);
}

bool ReadPresentationContext(PresentationContext& context) {
    AcquireSRWLockShared(&g_presentationContextLock);
    context = g_presentationContext;
    ReleaseSRWLockShared(&g_presentationContextLock);
    return context.valid && context.serial != 0;
}

bool HasConfiguredTransformInterpolationLayers() {
    return g_interpolateWorldTransforms ||
           g_interpolateCinematicTransforms ||
           g_interpolateShadowTransforms;
}

bool HasConfiguredSkeletalInterpolationLayers() {
    return g_interpolateFirstPersonSkeletons ||
           g_interpolateWorldSkeletons ||
           g_interpolateCinematicSkeletons;
}

bool HasConfiguredInterpolationLayers() {
    return HasConfiguredTransformInterpolationLayers() ||
           HasConfiguredSkeletalInterpolationLayers();
}

bool RuntimeTransformInterpolationEnabled() {
    return HasConfiguredTransformInterpolationLayers() &&
           g_transformInterpolationRuntimeEnabled.load(
               std::memory_order_relaxed);
}

bool RuntimeSkeletalInterpolationEnabled() {
    return HasConfiguredSkeletalInterpolationLayers() &&
           g_skeletalInterpolationRuntimeEnabled.load(
               std::memory_order_relaxed);
}

bool RuntimeFirstPersonHandsEnabled() {
    return g_stabilizeFirstPersonHands &&
           g_firstPersonHandsRuntimeEnabled.load(std::memory_order_relaxed);
}

const char* AdaptiveInterpolationModeName(AdaptiveInterpolationMode mode) {
    switch (mode) {
        case AdaptiveInterpolationMode::All:
            return "all";
        case AdaptiveInterpolationMode::TransformsOnly:
            return "transforms-only";
        case AdaptiveInterpolationMode::Off:
            return "off";
    }
    return "unknown";
}

void ApplyAdaptiveInterpolationModeFlags(AdaptiveInterpolationMode mode) {
    g_transformInterpolationRuntimeEnabled.store(
        mode != AdaptiveInterpolationMode::Off,
        std::memory_order_relaxed);
    g_skeletalInterpolationRuntimeEnabled.store(
        mode == AdaptiveInterpolationMode::All,
        std::memory_order_relaxed);
}

void SetAdaptiveInterpolationMode(AdaptiveInterpolationMode mode,
                                  double measuredFps,
                                  double predictedFps,
                                  const char* reason) {
    g_adaptiveInterpolationGate.mode = mode;
    g_adaptiveInterpolationGate.recoveryWindows = 0;
    ApplyAdaptiveInterpolationModeFlags(mode);
    if (std::isfinite(predictedFps)) {
        Log("Adaptive interpolation -> %s: measured cadence %.2f FPS, "
            "predicted next-profile cadence %.2f FPS (%s).",
            AdaptiveInterpolationModeName(mode), measuredFps, predictedFps,
            reason);
    } else {
        Log("Adaptive interpolation -> %s: measured cadence %.2f FPS (%s).",
            AdaptiveInterpolationModeName(mode), measuredFps, reason);
    }
}

void ResetAdaptiveInterpolationWindow() {
    g_adaptiveInterpolationGate.windowFrames = 0.0;
    g_adaptiveInterpolationGate.windowSimulationTicks = 0.0;
}

void SuspendAdaptiveInterpolationForManualControl() {
    if (g_enableAdaptiveInterpolation && !g_enableInterpolationAbProbe &&
        !g_adaptiveInterpolationManualOverride.exchange(
            true, std::memory_order_relaxed)) {
        Log("Adaptive interpolation suspended until the next game launch "
            "because a manual interpolation profile was selected.");
    }
}

// While a cutscene or slow motion keeps every configured layer on, the gate's
// own mode waits underneath and returns once neither override applies.
void ApplyAdaptiveInterpolationRuntimeFlags(const AdaptiveInterpolationGateState& gate) {
    if (gate.cutsceneOverride || gate.slowMotionOverride) {
        g_transformInterpolationRuntimeEnabled.store(true, std::memory_order_relaxed);
        g_skeletalInterpolationRuntimeEnabled.store(true, std::memory_order_relaxed);
    } else {
        ApplyAdaptiveInterpolationModeFlags(gate.mode);
    }
}

// Override frames do not describe gameplay cost, nor does a window spanning
// an override's edges, so restart measurement and drop pending cost learning.
void RestartAdaptiveMeasurement(AdaptiveInterpolationGateState& gate,
                                const PresentationContext& context) {
    ResetAdaptiveInterpolationWindow();
    gate.recoveryWindows = 0;
    gate.learnSkeletalPenalty = false;
    gate.learnTransformPenalty = false;
    gate.previousScaledTime = context.scaledTime;
    gate.previousSimulationTime = context.simulationTime;
}

// Slow motion (kill cams, executions, slowed-time powers) ramps the clock's
// timer 3 and timer 4 scales down together. The clock update derives the tick
// count from the larger of the two times the scaled timer's scale and divides
// each tick's simulation advance by that larger scale, so ticks become rarer
// and longer: new states arrive less often than frames, and further apart.
constexpr double kSlowMotionEnterTickRate = 0.75;
constexpr double kSlowMotionExitTickRate = 0.90;
constexpr double kMaximumClockScale = 4.0;
constexpr double kMinimumIntervalTickScale = 0.05;
constexpr double kIntervalScaleHoldSeconds = 0.5;
constexpr double kTimeScaleLogIntervalSeconds = 0.25;
constexpr float kTimeScaleLogThreshold = 0.01f;
constexpr std::uint32_t kTimeScaleLogLineLimit = 2000;

enum class SlowMotionTransition {
    None,
    Started,
    Ended,
};

struct ClockTimeScales {
    bool valid = false;
    double scaledTime = 0.0;
    double simulationTime = 0.0;
    float scaled = 0.0f;
    float simulation = 0.0f;
    float simulationTarget = 0.0f;
    float timer3 = 0.0f;
    float timer3Target = 0.0f;
    float timer4 = 0.0f;
    float timer4Target = 0.0f;
    std::int32_t frameTicks = -1;
};

ClockTimeScales ReadClockTimeScales() {
    ClockTimeScales scales{};
    auto* game = *reinterpret_cast<unsigned char**>(g_executableBase + g_layout->gamePointerRva);
    if (game == nullptr || *reinterpret_cast<std::uintptr_t*>(game) !=
                               g_executableBase + g_layout->gameVtable.rva) {
        return scales;
    }
    const unsigned char* clock = game + kClockOffset;
    memcpy(&scales.scaledTime, clock + kScaledTimeOffset, sizeof(scales.scaledTime));
    memcpy(&scales.simulationTime, clock + kSimulationTimeOffset,
           sizeof(scales.simulationTime));
    memcpy(&scales.scaled, clock + kClockScaledTimerScaleOffset, sizeof(float));
    memcpy(&scales.simulation, clock + kClockSimulationTimerScaleOffset, sizeof(float));
    memcpy(&scales.simulationTarget, clock + kClockSimulationTimerTargetScaleOffset,
           sizeof(float));
    memcpy(&scales.timer3, clock + kClockTimer3ScaleOffset, sizeof(float));
    memcpy(&scales.timer3Target, clock + kClockTimer3TargetScaleOffset, sizeof(float));
    memcpy(&scales.timer4, clock + kClockTimer4ScaleOffset, sizeof(float));
    memcpy(&scales.timer4Target, clock + kClockTimer4TargetScaleOffset, sizeof(float));
    memcpy(&scales.frameTicks, clock + kClockFrameTickCountOffset,
           sizeof(scales.frameTicks));
    scales.valid = true;
    return scales;
}

struct ClockTickScale {
    bool valid = false;
    // Simulation ticks per real second relative to the native 120.
    double tickRate = 1.0;
    // A tick advances simulation time by the native step divided by this.
    double tickScale = 1.0;
};

ClockTickScale ComputeClockTickScale(const ClockTimeScales& scales) {
    ClockTickScale result{};
    const double scaled = scales.scaled;
    const double timer3 = scales.timer3;
    const double timer4 = scales.timer4;
    if (!scales.valid || !std::isfinite(scaled) || !std::isfinite(timer3) ||
        !std::isfinite(timer4) || scaled < 0.0 || scaled > kMaximumClockScale ||
        timer3 > kMaximumClockScale || timer4 > kMaximumClockScale) {
        return result;
    }
    result.valid = true;
    result.tickScale = std::max(0.0, std::max(timer3, timer4));
    result.tickRate = scaled * result.tickScale;
    return result;
}

// The scales ramp smoothly, so the tick rate needs only hysteresis. A zero
// rate is stopped time and leaves the state unchanged.
SlowMotionTransition UpdateSlowMotionState(bool& active, double tickRate) {
    if (!(tickRate > 0.0)) {
        return SlowMotionTransition::None;
    }
    if (!active && tickRate < kSlowMotionEnterTickRate) {
        active = true;
        return SlowMotionTransition::Started;
    }
    if (active && tickRate >= kSlowMotionExitTickRate) {
        active = false;
        return SlowMotionTransition::Ended;
    }
    return SlowMotionTransition::None;
}

struct IntervalScaleState {
    double deepestTickScale = 1.0;
    double deepestScaledTime = 0.0;
};

// The sample-interval limits are written for native ticks, which slow motion
// lengthens by 1 / tickScale. Hold the deepest recent scale briefly so a pair
// captured during the slowdown still validates while the timers ramp back up.
double UpdateIntervalScale(IntervalScaleState& state, double tickScale,
                           double scaledTime) {
    const double clamped = Clamp(tickScale, kMinimumIntervalTickScale, 1.0);
    const double held = scaledTime - state.deepestScaledTime;
    if (clamped <= state.deepestTickScale ||
        !(held >= 0.0 && held <= kIntervalScaleHoldSeconds)) {
        state.deepestTickScale = clamped;
        state.deepestScaledTime = scaledTime;
    }
    return 1.0 / state.deepestTickScale;
}

struct ClockTimeScaleMonitor {
    bool slowMotion = false;
    IntervalScaleState intervalState{};
    double intervalScale = 1.0;
    bool hasPrevious = false;
    double previousScaledTime = 0.0;
    double previousSimulationTime = 0.0;
    double periodStartScaledTime = 0.0;
    double periodMinimumTickRate = 1.0;
    double periodMaximumSimulationStep = 0.0;
    double periodMaximumIntervalScale = 1.0;
    bool hasLoggedScales = false;
    std::array<float, 7> loggedScales{};
    double secondsSinceScaleLog = 0.0;
    std::uint32_t scaleLogLines = 0;
};

ClockTimeScaleMonitor g_clockTimeScaleMonitor;

bool SlowMotionActive() {
    return g_slowMotionActive.load(std::memory_order_relaxed);
}

double SampleIntervalScale() {
    return g_clockTimeScaleMonitor.intervalScale;
}

// Slow motion stretches one tick over many frames (at 5 %, ~20 native tick
// lengths, ~167 ms of real time). Presenting "now" between samples then means
// extrapolating a whole long tick ahead: skeletons overshoot (alpha up to 2) and
// snap back when the next pose arrives, and world models, whose extrapolation
// is capped at one native tick, freeze and step. While slow motion holds
// (intervalScale > 1) presentation trails the newest tick instead: pure
// interpolation, continuous across pair changes. Ctrl+SlowMotionKey compares.
std::atomic<bool> g_slowMotionPresentBehind{true};

// Slow-motion smoothness of the first-person hands: per presented frame, the
// summed joint translation change of the output palette. Even motion has
// steps near their mean; a step that overshoots and snaps shows as a large
// max and spread. Logged when slow motion ends, and once for normal speed.
struct HandsSmoothnessStats {
    std::uint64_t frames = 0;
    std::uint64_t extrapolated = 0;  // alpha > 1
    double alphaMin = 1.0e9;
    double alphaMax = -1.0e9;
    double stepSum = 0.0;
    double stepSquares = 0.0;
    double stepMax = 0.0;
    std::uint64_t reversals = 0;  // motion direction of the root-most moving joint flips
};
HandsSmoothnessStats g_handsSlowStats;
HandsSmoothnessStats g_handsNormalStats;
const void* g_handsLastModel = nullptr;
std::uint64_t g_handsLastSerial = 0;
std::array<float, 3 * kMaximumJointCount> g_handsLastTranslation{};
double g_handsLastDelta[3]{};

void NoteSlowMotionHandsOutput(const void* model, const void* palettePointer,
                               std::uint32_t joints, double alpha) {
    if (!g_logTimeScale || joints == 0 || joints > kMaximumJointCount) {
        return;
    }
    const auto* palette = static_cast<const d2_pose::JointMatrix*>(palettePointer);
    const std::uint64_t serial = g_presentationSerial.load(std::memory_order_relaxed);
    const bool continuous = model == g_handsLastModel && serial == g_handsLastSerial + 1;
    HandsSmoothnessStats& stats =
        g_clockTimeScaleMonitor.slowMotion ? g_handsSlowStats : g_handsNormalStats;
    double step = 0.0;
    double delta[3]{};
    for (std::uint32_t joint = 0; joint < joints; ++joint) {
        const float x = palette[joint].values[3];
        const float y = palette[joint].values[7];
        const float z = palette[joint].values[11];
        if (continuous) {
            const double dx = x - g_handsLastTranslation[joint * 3 + 0];
            const double dy = y - g_handsLastTranslation[joint * 3 + 1];
            const double dz = z - g_handsLastTranslation[joint * 3 + 2];
            step += std::sqrt(dx * dx + dy * dy + dz * dz);
            delta[0] += dx;
            delta[1] += dy;
            delta[2] += dz;
        }
        g_handsLastTranslation[joint * 3 + 0] = x;
        g_handsLastTranslation[joint * 3 + 1] = y;
        g_handsLastTranslation[joint * 3 + 2] = z;
    }
    if (continuous && std::isfinite(step)) {
        ++stats.frames;
        stats.extrapolated += alpha > 1.0 + 1.0e-6;
        stats.alphaMin = std::min(stats.alphaMin, alpha);
        stats.alphaMax = std::max(stats.alphaMax, alpha);
        stats.stepSum += step;
        stats.stepSquares += step * step;
        stats.stepMax = std::max(stats.stepMax, step);
        const double dot = delta[0] * g_handsLastDelta[0] + delta[1] * g_handsLastDelta[1] +
                           delta[2] * g_handsLastDelta[2];
        stats.reversals += dot < 0.0;
    }
    memcpy(g_handsLastDelta, delta, sizeof(delta));
    g_handsLastModel = model;
    g_handsLastSerial = serial;
}

void LogHandsSmoothness(const char* label, HandsSmoothnessStats& stats) {
    if (stats.frames == 0) {
        return;
    }
    const double mean = stats.stepSum / static_cast<double>(stats.frames);
    const double variance =
        std::max(0.0, stats.stepSquares / static_cast<double>(stats.frames) - mean * mean);
    Log("Hands smoothness (%s, present-behind %s): %llu frames, alpha %.2f..%.2f "
        "(%llu extrapolated), joint step mean %.4f sd %.4f max %.4f, direction reversals %llu.",
        label, g_slowMotionPresentBehind.load(std::memory_order_relaxed) ? "on" : "off",
        static_cast<unsigned long long>(stats.frames), stats.alphaMin, stats.alphaMax,
        static_cast<unsigned long long>(stats.extrapolated), mean, std::sqrt(variance),
        stats.stepMax, static_cast<unsigned long long>(stats.reversals));
    stats = {};
}

bool PresentBehindActive(double intervalScale) {
    return intervalScale > 1.0 + 1.0e-6 &&
           g_slowMotionPresentBehind.load(std::memory_order_relaxed);
}

double PresentBehindAlpha(double presentTime, double previousTime, double currentTime) {
    const double interval = currentTime - previousTime;
    if (!(interval > kTimeEpsilon)) {
        return 1.0;
    }
    return Clamp((presentTime - previousTime) / interval, 0.0, 1.0);
}

void UpdatePresentDelay(PresentDelayState& state, PresentationContext& context) {
    if (!(context.intervalScale > 1.0 + 1.0e-6)) {
        state.active = false;
        context.presentDelay = 0.0;
        return;
    }
    const double lead = context.scaledTime - context.simulationTime;
    if (!state.active) {
        state.active = true;
        state.tickTime = context.simulationTime;
        state.newest = 0;
        for (double& value : state.leads) {
            value = lead;
        }
    } else if (context.simulationTime != state.tickTime) {
        state.tickTime = context.simulationTime;
        state.newest = (state.newest + 1) % PresentDelayState::kTicks;
        state.leads[state.newest] = lead;
    } else {
        state.leads[state.newest] = std::max(state.leads[state.newest], lead);
    }
    double largest = state.leads[0];
    for (double value : state.leads) {
        largest = std::max(largest, value);
    }
    context.presentDelay =
        Clamp(largest, 0.0, kNativeSimulationStep * context.intervalScale);
}

bool TimeScaleChanged(float logged, float current) {
    if (std::isnan(logged) && std::isnan(current)) {
        return false;
    }
    return !(std::abs(current - logged) < kTimeScaleLogThreshold);
}

// Logs the clock's time scales whenever they move away from the last logged
// values, at most four times a second and for a bounded number of lines.
void MaybeLogClockTimeScales(ClockTimeScaleMonitor& monitor,
                             const ClockTimeScales& scales,
                             double elapsedSeconds) {
    monitor.secondsSinceScaleLog += elapsedSeconds;
    if (monitor.scaleLogLines >= kTimeScaleLogLineLimit) {
        return;
    }
    const std::array<float, 7> values = {
        scales.scaled, scales.simulation, scales.simulationTarget, scales.timer3,
        scales.timer3Target, scales.timer4, scales.timer4Target,
    };
    bool changed = !monitor.hasLoggedScales;
    for (std::size_t index = 0; index < values.size() && !changed; ++index) {
        changed = TimeScaleChanged(monitor.loggedScales[index], values[index]);
    }
    if (!changed || (monitor.hasLoggedScales &&
                     monitor.secondsSinceScaleLog < kTimeScaleLogIntervalSeconds)) {
        return;
    }
    monitor.hasLoggedScales = true;
    monitor.loggedScales = values;
    monitor.secondsSinceScaleLog = 0.0;
    ++monitor.scaleLogLines;
    Log("Clock time scales: scaled %.3f, simulation %.3f (target %.3f), "
        "timer3 %.3f (target %.3f), timer4 %.3f (target %.3f); %d ticks this "
        "frame.%s",
        scales.scaled, scales.simulation, scales.simulationTarget, scales.timer3,
        scales.timer3Target, scales.timer4, scales.timer4Target, scales.frameTicks,
        monitor.scaleLogLines == kTimeScaleLogLineLimit
            ? " Later time-scale changes are not logged this session."
            : "");
}

// Runs once per presented frame, before any layer evaluates it: keeps the
// slow-motion state and the sample-interval scale current and logs both.
void UpdateClockTimeScaleMonitor() {
    ClockTimeScaleMonitor& monitor = g_clockTimeScaleMonitor;
    const ClockTimeScales scales = ReadClockTimeScales();
    const ClockTickScale tick = ComputeClockTickScale(scales);
    if (!tick.valid || !std::isfinite(scales.scaledTime) ||
        !std::isfinite(scales.simulationTime)) {
        monitor.intervalScale = 1.0;
        monitor.hasPrevious = false;
        return;
    }
    const double scaledDelta = monitor.hasPrevious
        ? scales.scaledTime - monitor.previousScaledTime
        : 0.0;
    const double simulationStep = monitor.hasPrevious
        ? scales.simulationTime - monitor.previousSimulationTime
        : 0.0;
    monitor.hasPrevious = true;
    monitor.previousScaledTime = scales.scaledTime;
    monitor.previousSimulationTime = scales.simulationTime;
    monitor.intervalScale = UpdateIntervalScale(monitor.intervalState, tick.tickScale,
                                                scales.scaledTime);

    const SlowMotionTransition transition =
        UpdateSlowMotionState(monitor.slowMotion, tick.tickRate);
    g_slowMotionActive.store(monitor.slowMotion, std::memory_order_relaxed);
    if (transition == SlowMotionTransition::Started) {
        monitor.periodStartScaledTime = scales.scaledTime;
        monitor.periodMinimumTickRate = tick.tickRate;
        monitor.periodMaximumSimulationStep = 0.0;
        monitor.periodMaximumIntervalScale = monitor.intervalScale;
        if (g_logTimeScale) {
            Log("Slow motion detected: simulation ticks at %.0f%% of the native "
                "rate (timer3 %.3f, timer4 %.3f, scaled %.3f).",
                tick.tickRate * 100.0, scales.timer3, scales.timer4, scales.scaled);
            LogHandsSmoothness("normal speed before it", g_handsNormalStats);
        }
    }
    if (monitor.slowMotion || transition == SlowMotionTransition::Ended) {
        monitor.periodMinimumTickRate =
            std::min(monitor.periodMinimumTickRate, tick.tickRate);
        if (simulationStep > 0.0 && simulationStep < 1.0) {
            monitor.periodMaximumSimulationStep =
                std::max(monitor.periodMaximumSimulationStep, simulationStep);
        }
        monitor.periodMaximumIntervalScale =
            std::max(monitor.periodMaximumIntervalScale, monitor.intervalScale);
    }
    if (transition == SlowMotionTransition::Ended && g_logTimeScale) {
        LogHandsSmoothness("slow motion", g_handsSlowStats);
        Log("Normal time resumed after %.2f s of slow motion: deepest tick rate "
            "%.0f%% of native, longest simulation step between frames %.1f ms "
            "(interpolation limit up to %.0f ms).",
            scales.scaledTime - monitor.periodStartScaledTime,
            monitor.periodMinimumTickRate * 100.0,
            monitor.periodMaximumSimulationStep * 1000.0,
            kMaximumStateInterval * monitor.periodMaximumIntervalScale * 1000.0);
    }
    if (g_logTimeScale) {
        MaybeLogClockTimeScales(monitor, scales, Clamp(scaledDelta, 0.0, 1.0));
    }
}

const char* GameLogicStateName(std::int32_t state) {
    static constexpr const char* kNames[kGameLogicStateCount] = {
        "none", "in-game", "pause", "notification", "read-note", "cinematic",
        "main-menu", "journal", "power-wheel", "conversation", "black-market",
        "results", "tutorial", "game-over", "character-choice",
        "map-transition", "demo",
    };
    if (state < 0) {
        return "empty";
    }
    return state < kGameLogicStateCount ? kNames[state] : "unknown";
}

struct GameLogicStackSnapshot {
    bool valid = false;
    bool cinematic = false;
    bool cinematicStateMismatch = false;
    std::int32_t top = -1;
};

// Reads the game-logic state stack of the idGameLocal that supplies the
// presentation clock. Any failed identity check leaves the snapshot invalid.
GameLogicStackSnapshot ReadGameLogicStack() {
    GameLogicStackSnapshot snapshot{};
    auto* game = *reinterpret_cast<unsigned char**>(g_executableBase + g_layout->gamePointerRva);
    if (game == nullptr || *reinterpret_cast<std::uintptr_t*>(game) !=
                               g_executableBase + g_layout->gameVtable.rva) {
        return snapshot;
    }

    const unsigned char* manager = game + kGameLogicManagerOffset;
    unsigned char* owner = nullptr;
    std::uint32_t count = 0;
    const std::int32_t* ids = nullptr;
    memcpy(&owner, manager + kGameLogicOwnerOffset, sizeof(owner));
    memcpy(&count, manager + kGameLogicStackCountOffset, sizeof(count));
    memcpy(&ids, manager + kGameLogicStackDataOffset, sizeof(ids));
    count &= 0xFFFFFF;
    if (owner != game || count > kGameLogicStackLimit ||
        (count != 0 && ids == nullptr)) {
        return snapshot;
    }

    snapshot.valid = true;
    for (std::uint32_t index = 0; index < count; ++index) {
        snapshot.cinematic = snapshot.cinematic || ids[index] == kGameLogicStateCinematic;
    }
    snapshot.top = count != 0 ? ids[count - 1] : -1;
    if (snapshot.cinematic) {
        // Fail closed unless the cinematic slot holds the engine's own
        // arkGameLogicStateCinematic object.
        const unsigned char* state = nullptr;
        memcpy(&state, manager + kGameLogicStatesOffset +
                           kGameLogicStateCinematic * sizeof(void*), sizeof(state));
        std::uintptr_t vtable = 0;
        if (state != nullptr) {
            memcpy(&vtable, state, sizeof(vtable));
        }
        if (vtable != g_executableBase + g_layout->cinematicGameLogicStateVtable.rva) {
            snapshot.cinematic = false;
            snapshot.cinematicStateMismatch = true;
        }
    }
    return snapshot;
}

// Cutscenes are not gameplay, so a lower frame rate there is not worth
// stepping visibly. While the cinematic game-logic state is active, keep every
// configured layer on and leave adaptive cadence unmeasured; afterwards the
// gate resumes in the mode it had chosen for gameplay.
bool UpdateCutsceneInterpolationOverride(AdaptiveInterpolationGateState& gate,
                                         const PresentationContext& context) {
    if (!g_fullInterpolationInCutscenes || gate.cutsceneDetectionFailed) {
        return false;
    }

    const GameLogicStackSnapshot stack = ReadGameLogicStack();
    if (stack.cinematicStateMismatch) {
        gate.cutsceneDetectionFailed = true;
        Log("The cinematic game-logic slot does not hold the expected state "
            "object; cutscene detection is disabled for this session.");
    } else if (stack.valid && stack.top != gate.lastGameLogicState) {
        Log("Game-logic state: %s -> %s.",
            GameLogicStateName(gate.lastGameLogicState),
            GameLogicStateName(stack.top));
        gate.lastGameLogicState = stack.top;
    }

    const bool cutscene = !gate.cutsceneDetectionFailed && stack.valid && stack.cinematic;
    if (cutscene != gate.cutsceneOverride) {
        gate.cutsceneOverride = cutscene;
        RestartAdaptiveMeasurement(gate, context);
        ApplyAdaptiveInterpolationRuntimeFlags(gate);
        if (cutscene) {
            Log("Cutscene started: all configured interpolation layers are enabled "
                "and adaptive measurement is paused.");
        } else if (gate.slowMotionOverride) {
            Log("Cutscene ended; slow motion keeps every configured "
                "interpolation layer enabled.");
        } else {
            Log("Cutscene ended: adaptive interpolation resumes in %s mode.",
                AdaptiveInterpolationModeName(gate.mode));
        }
    }
    return gate.cutsceneOverride;
}

// Slow motion is where the layers matter most: the game delivers new states
// less often than frames. Keep every configured layer on while it lasts and
// leave adaptive cadence unmeasured, as for cutscenes.
bool UpdateSlowMotionInterpolationOverride(AdaptiveInterpolationGateState& gate,
                                           const PresentationContext& context) {
    if (!g_fullInterpolationInSlowMotion) {
        return false;
    }
    const bool slowMotion = SlowMotionActive();
    if (slowMotion != gate.slowMotionOverride) {
        gate.slowMotionOverride = slowMotion;
        RestartAdaptiveMeasurement(gate, context);
        ApplyAdaptiveInterpolationRuntimeFlags(gate);
        if (slowMotion) {
            Log("Slow motion started: all configured interpolation layers are "
                "enabled and adaptive measurement is paused.");
        } else if (gate.cutsceneOverride) {
            Log("Slow motion ended; the cutscene keeps every configured "
                "interpolation layer enabled.");
        } else {
            Log("Slow motion ended: adaptive interpolation resumes in %s mode.",
                AdaptiveInterpolationModeName(gate.mode));
        }
    }
    return gate.slowMotionOverride;
}

void UpdateAdaptiveInterpolationGate(const PresentationContext& context) {
    if (!g_enableAdaptiveInterpolation || g_enableInterpolationAbProbe ||
        g_adaptiveInterpolationManualOverride.load(std::memory_order_relaxed) ||
        !context.valid) {
        return;
    }

    AdaptiveInterpolationGateState& gate = g_adaptiveInterpolationGate;
    if (!gate.initialized) {
        gate.initialized = true;
        gate.previousScaledTime = context.scaledTime;
        gate.previousSimulationTime = context.simulationTime;
        gate.mode = AdaptiveInterpolationMode::All;
        return;
    }
    const bool cutscene = UpdateCutsceneInterpolationOverride(gate, context);
    const bool slowMotion = UpdateSlowMotionInterpolationOverride(gate, context);
    if (cutscene || slowMotion) {
        return;
    }

    const double scaledDelta = context.scaledTime - gate.previousScaledTime;
    const double simulationDelta =
        context.simulationTime - gate.previousSimulationTime;
    gate.previousScaledTime = context.scaledTime;
    gate.previousSimulationTime = context.simulationTime;
    if (!(scaledDelta > kTimeEpsilon) || scaledDelta > 0.25 ||
        simulationDelta < -kTimeEpsilon || simulationDelta > 0.10) {
        ResetAdaptiveInterpolationWindow();
        gate.recoveryWindows = 0;
        return;
    }

    gate.windowFrames += 1.0;
    gate.windowSimulationTicks +=
        std::max(0.0, simulationDelta) / kNativeSimulationStep;
    if (gate.windowSimulationTicks < kAdaptiveWindowSimulationTicks) {
        return;
    }

    const double cadenceFps = (1.0 / kNativeSimulationStep) *
        gate.windowFrames / gate.windowSimulationTicks;
    ResetAdaptiveInterpolationWindow();
    if (!(cadenceFps > 1.0) || !std::isfinite(cadenceFps)) {
        gate.recoveryWindows = 0;
        return;
    }
    const double frameSeconds = 1.0 / cadenceFps;

    if (gate.mode == AdaptiveInterpolationMode::All) {
        gate.recoveryWindows = 0;
        if (cadenceFps < kAdaptiveAllMinimumFps) {
            gate.lastAllFrameSeconds = frameSeconds;
            gate.learnSkeletalPenalty = true;
            SetAdaptiveInterpolationMode(
                AdaptiveInterpolationMode::TransformsOnly, cadenceFps,
                std::numeric_limits<double>::quiet_NaN(),
                "full interpolation lacks useful native-rate headroom");
        }
        return;
    }

    if (gate.mode == AdaptiveInterpolationMode::TransformsOnly) {
        if (gate.learnSkeletalPenalty) {
            gate.skeletalPenaltySeconds = std::max(
                0.0, gate.lastAllFrameSeconds - frameSeconds);
            gate.skeletalPenaltyReferenceFrameSeconds = frameSeconds;
            gate.hasSkeletalPenalty = true;
            gate.learnSkeletalPenalty = false;
            Log("Adaptive interpolation learned skeletal cost %.3f ms/frame.",
                gate.skeletalPenaltySeconds * 1000.0);
        }
        if (cadenceFps < kAdaptiveTransformsMinimumFps) {
            gate.lastTransformFrameSeconds = frameSeconds;
            gate.learnTransformPenalty = true;
            SetAdaptiveInterpolationMode(
                AdaptiveInterpolationMode::Off, cadenceFps,
                std::numeric_limits<double>::quiet_NaN(),
                "transform-only interpolation remains below native-rate guard");
            return;
        }

        const double predictedAllFps = gate.hasSkeletalPenalty
            ? 1.0 / (frameSeconds + gate.skeletalPenaltySeconds)
            : cadenceFps >= 200.0 ? cadenceFps
                                  : std::numeric_limits<double>::quiet_NaN();
        const bool predictedAllHasHeadroom =
            std::isfinite(predictedAllFps) &&
            predictedAllFps >= kAdaptiveAllRecoveryFps;
        const bool skeletalCostContextChanged = gate.hasSkeletalPenalty &&
            gate.skeletalPenaltyReferenceFrameSeconds > kTimeEpsilon &&
            frameSeconds <= gate.skeletalPenaltyReferenceFrameSeconds *
                kAdaptiveCostRefreshFrameTimeRatio &&
            cadenceFps >= kAdaptiveAllCostRefreshMinimumFps;
        if (predictedAllHasHeadroom || skeletalCostContextChanged) {
            if (++gate.recoveryWindows >= kAdaptiveRecoveryWindowCount) {
                SetAdaptiveInterpolationMode(
                    AdaptiveInterpolationMode::All, cadenceFps,
                    predictedAllFps,
                    predictedAllHasHeadroom
                        ? "measured headroom supports full interpolation"
                        : "scene cadence improved enough to refresh skeletal cost");
            }
        } else {
            gate.recoveryWindows = 0;
        }
        return;
    }

    if (gate.learnTransformPenalty) {
        gate.transformPenaltySeconds = std::max(
            0.0, gate.lastTransformFrameSeconds - frameSeconds);
        gate.transformPenaltyReferenceFrameSeconds = frameSeconds;
        gate.hasTransformPenalty = true;
        gate.learnTransformPenalty = false;
        Log("Adaptive interpolation learned transform cost %.3f ms/frame.",
            gate.transformPenaltySeconds * 1000.0);
    }
    const double predictedTransformFps = gate.hasTransformPenalty
        ? 1.0 / (frameSeconds + gate.transformPenaltySeconds)
        : cadenceFps >= 180.0 ? cadenceFps
                              : std::numeric_limits<double>::quiet_NaN();
    const bool predictedTransformsHaveHeadroom =
        std::isfinite(predictedTransformFps) &&
        predictedTransformFps >= kAdaptiveTransformsRecoveryFps;
    const bool transformCostContextChanged = gate.hasTransformPenalty &&
        gate.transformPenaltyReferenceFrameSeconds > kTimeEpsilon &&
        frameSeconds <= gate.transformPenaltyReferenceFrameSeconds *
            kAdaptiveCostRefreshFrameTimeRatio &&
        cadenceFps >= kAdaptiveTransformCostRefreshMinimumFps;
    if (predictedTransformsHaveHeadroom || transformCostContextChanged) {
        if (++gate.recoveryWindows >= kAdaptiveRecoveryWindowCount) {
            SetAdaptiveInterpolationMode(
                AdaptiveInterpolationMode::TransformsOnly, cadenceFps,
                predictedTransformFps,
                predictedTransformsHaveHeadroom
                    ? "measured headroom supports transform interpolation"
                    : "scene cadence improved enough to refresh transform cost");
        }
    } else {
        gate.recoveryWindows = 0;
    }
}

InterpolationAbCounterSnapshot CaptureInterpolationAbCounters() {
    InterpolationAbCounterSnapshot counters{};
    counters.renderModelHookCalls =
        g_abRenderModelHookCalls.load(std::memory_order_relaxed);
    counters.firstPersonRootCorrections =
        g_abFirstPersonRootCorrections.load(std::memory_order_relaxed);
    counters.worldCandidates =
        g_worldDiagnostics.candidates.load(std::memory_order_relaxed);
    counters.worldAdjustments =
        g_worldTransformAdjustedCount.load(std::memory_order_relaxed);
    counters.skeletalHookCalls =
        g_abSkeletalHookCalls.load(std::memory_order_relaxed);
    counters.skeletalPrepareCalls =
        g_skeletalDiagnostics.calls.load(std::memory_order_relaxed);
    counters.skeletalAdjustments =
        g_skeletalDiagnostics.adjustedUploads.load(std::memory_order_relaxed);
    counters.forcedUploads =
        g_skeletalDiagnostics.forcedUploads.load(std::memory_order_relaxed);
    counters.renderModelHookTicks =
        g_abRenderModelHookTicks.load(std::memory_order_relaxed);
    counters.renderModelOriginalTicks =
        g_abRenderModelOriginalTicks.load(std::memory_order_relaxed);
    counters.skeletalHookTicks =
        g_abSkeletalHookTicks.load(std::memory_order_relaxed);
    counters.skeletalOriginalTicks =
        g_abSkeletalOriginalTicks.load(std::memory_order_relaxed);
    counters.sourceFlushTicks =
        g_abSourceFlushTicks.load(std::memory_order_relaxed);
    counters.sourceFlushOriginalTicks =
        g_abSourceFlushOriginalTicks.load(std::memory_order_relaxed);
    counters.sourceWrites = g_abSourceWrites.load(std::memory_order_relaxed);
    return counters;
}

std::uint64_t CounterDelta(std::uint64_t current, std::uint64_t previous) {
    return current >= previous ? current - previous : 0;
}

double InterpolationAbPercentile(double percentile) {
    const std::uint64_t sampleCount = g_interpolationAbProbe.sampledFrames;
    if (sampleCount == 0) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const std::uint64_t target = static_cast<std::uint64_t>(
        std::ceil(percentile * static_cast<double>(sampleCount)));
    std::uint64_t cumulative = 0;
    for (std::size_t index = 0;
         index < g_interpolationAbProbe.histogram.size(); ++index) {
        cumulative += g_interpolationAbProbe.histogram[index];
        if (cumulative >= target) {
            return (static_cast<double>(index) + 0.5) *
                   kAbProbeHistogramBinMilliseconds;
        }
    }
    return (static_cast<double>(kAbProbeHistogramBinCount) - 0.5) *
           kAbProbeHistogramBinMilliseconds;
}

void LogInterpolationAbTiming(const InterpolationAbCounterSnapshot& current,
                              double averageFrameMilliseconds) {
    const InterpolationAbCounterSnapshot& start =
        g_interpolationAbProbe.countersAtStart;
    const double frames = static_cast<double>(
        g_interpolationAbProbe.sampledFrames);
    const double ticksPerMillisecond =
        static_cast<double>(g_interpolationAbProbe.frequency.QuadPart) / 1000.0;
    if (!(frames > 0.0) || !(ticksPerMillisecond > 0.0)) {
        return;
    }
    const auto perFrame = [&](std::uint64_t now, std::uint64_t then) {
        return static_cast<double>(CounterDelta(now, then)) /
               ticksPerMillisecond / frames;
    };
    const double modelTotal =
        perFrame(current.renderModelHookTicks, start.renderModelHookTicks);
    const double modelEngine =
        perFrame(current.renderModelOriginalTicks, start.renderModelOriginalTicks);
    const double poseTotal =
        perFrame(current.skeletalHookTicks, start.skeletalHookTicks);
    const double poseEngine =
        perFrame(current.skeletalOriginalTicks, start.skeletalOriginalTicks);
    const double flushTotal =
        perFrame(current.sourceFlushTicks, start.sourceFlushTicks);
    const double flushEngine =
        perFrame(current.sourceFlushOriginalTicks, start.sourceFlushOriginalTicks);
    const double modelPlugin = std::max(0.0, modelTotal - modelEngine);
    const double posePlugin = std::max(0.0, poseTotal - poseEngine);
    const double flushPlugin = std::max(0.0, flushTotal - flushEngine);
    const double pluginTotal = modelPlugin + posePlugin + flushPlugin;
    Log("A/B segment %llu hook CPU per sampled frame (all threads): "
        "modelHook plugin=%.3fms engine=%.3fms calls=%.1f; poseHook "
        "plugin=%.3fms engine=%.3fms calls=%.1f; sourceFlush plugin=%.3fms "
        "engine=%.3fms writes=%.1f; plugin total=%.3fms "
        "(%.1f%% of the %.3fms average frame).",
        static_cast<unsigned long long>(g_interpolationAbProbe.segmentId),
        modelPlugin, modelEngine,
        static_cast<double>(CounterDelta(current.renderModelHookCalls,
                                         start.renderModelHookCalls)) / frames,
        posePlugin, poseEngine,
        static_cast<double>(CounterDelta(current.skeletalHookCalls,
                                         start.skeletalHookCalls)) / frames,
        flushPlugin, flushEngine,
        static_cast<double>(CounterDelta(current.sourceWrites,
                                         start.sourceWrites)) / frames,
        pluginTotal,
        averageFrameMilliseconds > 0.0
            ? 100.0 * pluginTotal / averageFrameMilliseconds : 0.0,
        averageFrameMilliseconds);
}

void ReportInterpolationAbSegment(const char* reason) {
    if (!g_interpolationAbProbe.capturing) {
        return;
    }

    const InterpolationAbCounterSnapshot current =
        CaptureInterpolationAbCounters();
    if (g_interpolationAbProbe.sampledFrames == 0 ||
        !(g_interpolationAbProbe.sampledSeconds > 0.0)) {
        Log("A/B segment %llu ended (%s): transforms=%s(%s) skeletons=%s hands=%s, "
            "serial=%llu..%llu; no post-warm-up samples were captured.",
            static_cast<unsigned long long>(g_interpolationAbProbe.segmentId),
            reason,
            g_interpolationAbProbe.transformInterpolationEnabled ? "on" : "off",
            g_interpolationAbProbe.sourceLevelTransforms ? "source" : "per-draw",
            g_interpolationAbProbe.skeletalInterpolationEnabled ? "on" : "off",
            g_interpolationAbProbe.firstPersonHandsEnabled ? "on" : "off",
            static_cast<unsigned long long>(
                g_interpolationAbProbe.startPresentationSerial),
            static_cast<unsigned long long>(
                g_interpolationAbProbe.lastPresentationSerial));
        return;
    }

    const double averageFrameMilliseconds =
        1000.0 * g_interpolationAbProbe.sampledSeconds /
        static_cast<double>(g_interpolationAbProbe.sampledFrames);
    const double averageFps =
        static_cast<double>(g_interpolationAbProbe.sampledFrames) /
        g_interpolationAbProbe.sampledSeconds;
    const double cadenceFps =
        g_interpolationAbProbe.simulationTicks > kTimeEpsilon
            ? (1.0 / kNativeSimulationStep) *
                  static_cast<double>(g_interpolationAbProbe.cadenceFrames) /
                  g_interpolationAbProbe.simulationTicks
            : std::numeric_limits<double>::quiet_NaN();

    Log("A/B segment %llu ended (%s): transforms=%s(%s) skeletons=%s hands=%s, "
        "serial=%llu..%llu, warmup=%.1fs/%llu frames, sample=%.3fs/%llu "
        "frames; avg=%.3fms %.2fFPS, p50=%.3fms p95=%.3fms p99=%.3fms "
        "min=%.3fms max=%.3fms; cadence=%.2fFPS ticks[zero=%llu one=%llu "
        "multi=%llu invalid=%llu]; work[modelHooks=%llu fpRoots=%llu "
        "worldCandidates=%llu worldAdjusted=%llu poseHooks=%llu "
        "posePrepareCalls=%llu poseAdjusted=%llu forcedUploads=%llu].",
        static_cast<unsigned long long>(g_interpolationAbProbe.segmentId),
        reason,
        g_interpolationAbProbe.transformInterpolationEnabled ? "on" : "off",
        g_interpolationAbProbe.sourceLevelTransforms ? "source" : "per-draw",
        g_interpolationAbProbe.skeletalInterpolationEnabled ? "on" : "off",
        g_interpolationAbProbe.firstPersonHandsEnabled ? "on" : "off",
        static_cast<unsigned long long>(
            g_interpolationAbProbe.sampleStartPresentationSerial),
        static_cast<unsigned long long>(
            g_interpolationAbProbe.lastPresentationSerial),
        kAbProbeWarmupSeconds,
        static_cast<unsigned long long>(g_interpolationAbProbe.warmupFrames),
        g_interpolationAbProbe.sampledSeconds,
        static_cast<unsigned long long>(g_interpolationAbProbe.sampledFrames),
        averageFrameMilliseconds, averageFps,
        InterpolationAbPercentile(0.50),
        InterpolationAbPercentile(0.95),
        InterpolationAbPercentile(0.99),
        g_interpolationAbProbe.minimumFrameMilliseconds,
        g_interpolationAbProbe.maximumFrameMilliseconds,
        cadenceFps,
        static_cast<unsigned long long>(g_interpolationAbProbe.zeroTickFrames),
        static_cast<unsigned long long>(g_interpolationAbProbe.oneTickFrames),
        static_cast<unsigned long long>(
            g_interpolationAbProbe.multipleTickFrames),
        static_cast<unsigned long long>(
            g_interpolationAbProbe.invalidCadenceFrames),
        static_cast<unsigned long long>(CounterDelta(
            current.renderModelHookCalls,
            g_interpolationAbProbe.countersAtStart.renderModelHookCalls)),
        static_cast<unsigned long long>(CounterDelta(
            current.firstPersonRootCorrections,
            g_interpolationAbProbe.countersAtStart.firstPersonRootCorrections)),
        static_cast<unsigned long long>(CounterDelta(
            current.worldCandidates,
            g_interpolationAbProbe.countersAtStart.worldCandidates)),
        static_cast<unsigned long long>(CounterDelta(
            current.worldAdjustments,
            g_interpolationAbProbe.countersAtStart.worldAdjustments)),
        static_cast<unsigned long long>(CounterDelta(
            current.skeletalHookCalls,
            g_interpolationAbProbe.countersAtStart.skeletalHookCalls)),
        static_cast<unsigned long long>(CounterDelta(
            current.skeletalPrepareCalls,
            g_interpolationAbProbe.countersAtStart.skeletalPrepareCalls)),
        static_cast<unsigned long long>(CounterDelta(
            current.skeletalAdjustments,
            g_interpolationAbProbe.countersAtStart.skeletalAdjustments)),
        static_cast<unsigned long long>(CounterDelta(
            current.forcedUploads,
            g_interpolationAbProbe.countersAtStart.forcedUploads)));
    LogInterpolationAbTiming(current, averageFrameMilliseconds);
}

void StartInterpolationAbSegment() {
    g_interpolationAbProbe = {};
    if (!QueryPerformanceFrequency(&g_interpolationAbProbe.frequency) ||
        g_interpolationAbProbe.frequency.QuadPart <= 0 ||
        !QueryPerformanceCounter(&g_interpolationAbProbe.segmentStartCounter)) {
        Log("A/B probe could not initialize the performance counter.");
        return;
    }
    g_interpolationAbProbe.capturing = true;
    g_interpolationAbProbe.transformInterpolationEnabled =
        RuntimeTransformInterpolationEnabled();
    g_interpolationAbProbe.skeletalInterpolationEnabled =
        RuntimeSkeletalInterpolationEnabled();
    g_interpolationAbProbe.firstPersonHandsEnabled =
        RuntimeFirstPersonHandsEnabled();
    g_interpolationAbProbe.sourceLevelTransforms = SourceLevelWritesSelected();
    g_interpolationAbProbe.segmentId = g_nextInterpolationAbSegmentId++;
    g_interpolationAbProbe.startPresentationSerial =
        g_presentationSerial.load(std::memory_order_acquire);
    g_interpolationAbProbe.lastPresentationSerial =
        g_interpolationAbProbe.startPresentationSerial;
    Log("A/B segment %llu started: transforms=%s(%s) skeletons=%s hands=%s at "
        "presentation serial %llu; first %.1f seconds are warm-up.",
        static_cast<unsigned long long>(g_interpolationAbProbe.segmentId),
        g_interpolationAbProbe.transformInterpolationEnabled ? "on" : "off",
        g_interpolationAbProbe.sourceLevelTransforms ? "source" : "per-draw",
        g_interpolationAbProbe.skeletalInterpolationEnabled ? "on" : "off",
        g_interpolationAbProbe.firstPersonHandsEnabled ? "on" : "off",
        static_cast<unsigned long long>(
            g_interpolationAbProbe.startPresentationSerial),
        kAbProbeWarmupSeconds);
    QueryPerformanceCounter(&g_interpolationAbProbe.segmentStartCounter);
}

void StopInterpolationAbSegment(const char* reason) {
    ReportInterpolationAbSegment(reason);
    g_interpolationAbProbe.capturing = false;
    g_interpolationAbProbe.hasPreviousFrame = false;
}

void RecordInterpolationAbFrame(const PresentationContext& context) {
    if (!g_enableInterpolationAbProbe ||
        !g_interpolationAbProbe.capturing || !context.valid) {
        return;
    }

    LARGE_INTEGER now{};
    if (!QueryPerformanceCounter(&now)) {
        return;
    }
    g_interpolationAbProbe.lastPresentationSerial = context.serial;
    if (!g_interpolationAbProbe.hasPreviousFrame) {
        g_interpolationAbProbe.previousFrameCounter = now;
        g_interpolationAbProbe.previousScaledTime = context.scaledTime;
        g_interpolationAbProbe.previousSimulationTime = context.simulationTime;
        g_interpolationAbProbe.hasPreviousFrame = true;
        return;
    }

    const double counterFrequency = static_cast<double>(
        g_interpolationAbProbe.frequency.QuadPart);
    const double elapsedSeconds = static_cast<double>(
        now.QuadPart - g_interpolationAbProbe.previousFrameCounter.QuadPart) /
        counterFrequency;
    const double sinceSegmentStart = static_cast<double>(
        now.QuadPart - g_interpolationAbProbe.segmentStartCounter.QuadPart) /
        counterFrequency;
    const double scaledDelta =
        context.scaledTime - g_interpolationAbProbe.previousScaledTime;
    const double simulationDelta =
        context.simulationTime - g_interpolationAbProbe.previousSimulationTime;
    g_interpolationAbProbe.previousFrameCounter = now;
    g_interpolationAbProbe.previousScaledTime = context.scaledTime;
    g_interpolationAbProbe.previousSimulationTime = context.simulationTime;

    if (sinceSegmentStart < kAbProbeWarmupSeconds) {
        ++g_interpolationAbProbe.warmupFrames;
        return;
    }
    if (!g_interpolationAbProbe.samplingStarted) {
        g_interpolationAbProbe.samplingStarted = true;
        g_interpolationAbProbe.sampleStartPresentationSerial = context.serial;
        g_interpolationAbProbe.countersAtStart = CaptureInterpolationAbCounters();
        return;
    }
    if (!(elapsedSeconds > 0.0) || elapsedSeconds > 0.5) {
        ++g_interpolationAbProbe.invalidCadenceFrames;
        return;
    }

    const double frameMilliseconds = elapsedSeconds * 1000.0;
    ++g_interpolationAbProbe.sampledFrames;
    g_interpolationAbProbe.sampledSeconds += elapsedSeconds;
    g_interpolationAbProbe.minimumFrameMilliseconds = std::min(
        g_interpolationAbProbe.minimumFrameMilliseconds, frameMilliseconds);
    g_interpolationAbProbe.maximumFrameMilliseconds = std::max(
        g_interpolationAbProbe.maximumFrameMilliseconds, frameMilliseconds);
    const std::size_t histogramIndex = std::min<std::size_t>(
        static_cast<std::size_t>(frameMilliseconds /
                                 kAbProbeHistogramBinMilliseconds),
        kAbProbeHistogramBinCount - 1);
    ++g_interpolationAbProbe.histogram[histogramIndex];

    if (scaledDelta > kTimeEpsilon && scaledDelta <= 0.5 &&
        simulationDelta >= -kTimeEpsilon && simulationDelta <= 0.5) {
        const double ticks = std::max(0.0, simulationDelta) /
                             kNativeSimulationStep;
        g_interpolationAbProbe.simulationTicks += ticks;
        ++g_interpolationAbProbe.cadenceFrames;
        if (ticks < 0.5) {
            ++g_interpolationAbProbe.zeroTickFrames;
        } else if (ticks < 1.5) {
            ++g_interpolationAbProbe.oneTickFrames;
        } else {
            ++g_interpolationAbProbe.multipleTickFrames;
        }
    } else {
        ++g_interpolationAbProbe.invalidCadenceFrames;
    }
}


// ---------------------------------------------------------------------------
// Audible toggle feedback (Diagnostics/ToggleSounds). Beep() blocks for the
// tone's duration, so tones are queued to a dedicated worker thread and the
// game thread only appends to the queue.
// ---------------------------------------------------------------------------

struct ToggleTone {
    DWORD frequency;  // 0 = silence
    DWORD milliseconds;
};

enum class ToggleCue {
    On,
    Off,
    Unavailable,
    SegmentStart,
    SegmentStop,
    MethodSource,
    MethodPerDraw,
};

SRWLOCK g_toggleToneLock = SRWLOCK_INIT;
CONDITION_VARIABLE g_toggleToneReady = CONDITION_VARIABLE_INIT;
std::vector<ToggleTone> g_toggleTones;
std::atomic<bool> g_toggleToneThreadStarted{false};

DWORD WINAPI ToggleToneThread(void*) {
    std::vector<ToggleTone> tones;
    for (;;) {
        AcquireSRWLockExclusive(&g_toggleToneLock);
        while (g_toggleTones.empty()) {
            SleepConditionVariableSRW(&g_toggleToneReady, &g_toggleToneLock,
                                      INFINITE, 0);
        }
        tones.swap(g_toggleTones);
        ReleaseSRWLockExclusive(&g_toggleToneLock);
        for (const ToggleTone& tone : tones) {
            if (tone.frequency == 0) {
                Sleep(tone.milliseconds);
            } else {
                Beep(tone.frequency, tone.milliseconds);
            }
        }
        tones.clear();
    }
}

void QueueToggleTones(std::initializer_list<ToggleTone> tones) {
    if (!g_toggleSounds) {
        return;
    }
    if (!g_toggleToneThreadStarted.exchange(true, std::memory_order_acq_rel)) {
        HANDLE thread = CreateThread(nullptr, 0, ToggleToneThread, nullptr, 0, nullptr);
        if (thread == nullptr) {
            g_toggleSounds = false;
            return;
        }
        CloseHandle(thread);
    }
    AcquireSRWLockExclusive(&g_toggleToneLock);
    // A held key or rapid presses must not build up a backlog.
    if (g_toggleTones.size() < 32) {
        g_toggleTones.insert(g_toggleTones.end(), tones.begin(), tones.end());
    }
    ReleaseSRWLockExclusive(&g_toggleToneLock);
    WakeConditionVariable(&g_toggleToneReady);
}

// Rising = on, falling = off, a low buzz = not available, a single click =
// segment start, a double click = segment stop, high two-tone = source-level
// method, low two-tone = per-draw method.
void PlayToggleCue(ToggleCue cue) {
    switch (cue) {
        case ToggleCue::On:
            QueueToggleTones({{600, 70}, {900, 90}});
            break;
        case ToggleCue::Off:
            QueueToggleTones({{900, 70}, {600, 90}});
            break;
        case ToggleCue::Unavailable:
            QueueToggleTones({{220, 180}});
            break;
        case ToggleCue::SegmentStart:
            QueueToggleTones({{1800, 25}});
            break;
        case ToggleCue::SegmentStop:
            QueueToggleTones({{1800, 25}, {0, 60}, {1800, 25}});
            break;
        case ToggleCue::MethodSource:
            QueueToggleTones({{1200, 80}, {1500, 110}});
            break;
        case ToggleCue::MethodPerDraw:
            QueueToggleTones({{450, 80}, {330, 110}});
            break;
    }
}

// Alt+F11 profile index: 1 = all, 2 = transforms only, 3 = skeletons only,
// 4 = off; one short beep per index.
void PlayProfileCue(int index) {
    switch (index) {
        case 1:
            QueueToggleTones({{800, 60}});
            break;
        case 2:
            QueueToggleTones({{800, 60}, {0, 70}, {800, 60}});
            break;
        case 3:
            QueueToggleTones({{800, 60}, {0, 70}, {800, 60}, {0, 70}, {800, 60}});
            break;
        default:
            QueueToggleTones({{800, 60}, {0, 70}, {800, 60}, {0, 70}, {800, 60},
                              {0, 70}, {800, 60}});
            break;
    }
}

void HandleInterpolationAbControls() {
    const bool f11IsDown = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
    if (f11IsDown && !g_f11WasDown) {
        const bool controlIsDown =
            (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool altIsDown =
            (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
        const bool shiftIsDown =
            (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        if (controlIsDown && shiftIsDown) {
            if (g_renderModelGpuCopyHookSkipped) {
                PlayToggleCue(ToggleCue::Unavailable);
                Log("Ctrl+Shift+F11: the per-draw hook is not installed in source "
                    "mode; set Diagnostics/InterpolationABProbe=1 to compare methods.");
            } else if (!g_sourceLevelInstalled || !g_sourceLevelWrites) {
                PlayToggleCue(ToggleCue::Unavailable);
                Log("Ctrl+Shift+F11: the source-level transform method is not "
                    "available (requires SourceLevelTransforms=1 and "
                    "SourceLevelWrites=1 on a supported executable).");
            } else {
                const bool wasCapturing = g_interpolationAbProbe.capturing;
                if (wasCapturing) {
                    StopInterpolationAbSegment("Ctrl+Shift+F11 method change");
                }
                const bool nowSource = !g_sourceLevelRuntimeEnabled.load(
                    std::memory_order_relaxed);
                g_sourceLevelRuntimeEnabled.store(nowSource,
                                                  std::memory_order_relaxed);
                PlayToggleCue(nowSource ? ToggleCue::MethodSource
                                        : ToggleCue::MethodPerDraw);
                Log("Ctrl+Shift+F11: world-transform method is now %s%s.",
                    nowSource ? "source-level (render-world flush)" : "per-draw",
                    wasCapturing ? "; the running A/B segment was restarted" : "");
                if (wasCapturing) {
                    StartInterpolationAbSegment();
                }
            }
        } else if (controlIsDown) {
            if (!g_enableInterpolationAbProbe) {
                PlayToggleCue(ToggleCue::Unavailable);
                Log("Ctrl+F11: A/B measurement is unavailable because "
                    "Diagnostics/InterpolationABProbe is disabled.");
            } else if (g_interpolationAbProbe.capturing) {
                PlayToggleCue(ToggleCue::SegmentStop);
                StopInterpolationAbSegment("Ctrl+F11 stop");
                Log("Ctrl+F11: A/B measurement stopped; travel frames will "
                    "not be sampled.");
            } else {
                PlayToggleCue(ToggleCue::SegmentStart);
                StartInterpolationAbSegment();
            }
        } else if (altIsDown) {
            if (!HasConfiguredInterpolationLayers()) {
                PlayToggleCue(ToggleCue::Unavailable);
                Log("Alt+F11: no interpolation layers are enabled by "
                    "configuration.");
            } else {
                SuspendAdaptiveInterpolationForManualControl();
                const bool transformsEnabled =
                    g_transformInterpolationRuntimeEnabled.load(
                        std::memory_order_relaxed);
                const bool skeletonsEnabled =
                    g_skeletalInterpolationRuntimeEnabled.load(
                        std::memory_order_relaxed);
                bool nextTransforms = true;
                bool nextSkeletons = true;
                if (transformsEnabled && skeletonsEnabled) {
                    nextTransforms = true;
                    nextSkeletons = false;
                } else if (transformsEnabled) {
                    nextTransforms = false;
                    nextSkeletons = true;
                } else if (skeletonsEnabled) {
                    nextTransforms = false;
                    nextSkeletons = false;
                }
                const bool wasCapturing = g_interpolationAbProbe.capturing;
                if (wasCapturing) {
                    StopInterpolationAbSegment("Alt+F11 profile change");
                }
                g_transformInterpolationRuntimeEnabled.store(
                    nextTransforms, std::memory_order_relaxed);
                g_skeletalInterpolationRuntimeEnabled.store(
                    nextSkeletons, std::memory_order_relaxed);
                const int profileIndex = nextTransforms
                    ? (nextSkeletons ? 1 : 2)
                    : (nextSkeletons ? 3 : 4);
                PlayProfileCue(profileIndex);
                Log("Alt+F11: interpolation profile %d/4 transforms=%s "
                    "skeletons=%s; first-person root remains unchanged.",
                    profileIndex, nextTransforms ? "on" : "off",
                    nextSkeletons ? "on" : "off");
                if (wasCapturing) {
                    StartInterpolationAbSegment();
                }
            }
        } else if (shiftIsDown) {
            if (!g_stabilizeFirstPersonHands) {
                PlayToggleCue(ToggleCue::Unavailable);
                Log("Shift+F11: first-person root stabilization is disabled "
                    "by configuration.");
            } else {
                const bool nowEnabled =
                    !g_firstPersonHandsRuntimeEnabled.load(
                        std::memory_order_relaxed);
                const bool wasCapturing = g_interpolationAbProbe.capturing;
                if (wasCapturing) {
                    StopInterpolationAbSegment("Shift+F11 mode change");
                }
                g_firstPersonHandsRuntimeEnabled.store(
                    nowEnabled, std::memory_order_relaxed);
                PlayToggleCue(nowEnabled ? ToggleCue::On : ToggleCue::Off);
                Log("Shift+F11: first-person root stabilization %s; camera "
                    "prediction remains unchanged.",
                    nowEnabled ? "enabled" : "disabled");
                if (wasCapturing) {
                    StartInterpolationAbSegment();
                }
            }
        } else if (!HasConfiguredInterpolationLayers()) {
            PlayToggleCue(ToggleCue::Unavailable);
            Log("F11: no interpolation layers are enabled by configuration.");
        } else {
            SuspendAdaptiveInterpolationForManualControl();
            const bool anyEnabled =
                g_transformInterpolationRuntimeEnabled.load(
                    std::memory_order_relaxed) ||
                g_skeletalInterpolationRuntimeEnabled.load(
                    std::memory_order_relaxed);
            const bool nowEnabled = !anyEnabled;
            const bool wasCapturing = g_interpolationAbProbe.capturing;
            if (wasCapturing) {
                StopInterpolationAbSegment("F11 mode change");
            }
            g_transformInterpolationRuntimeEnabled.store(
                nowEnabled, std::memory_order_relaxed);
            g_skeletalInterpolationRuntimeEnabled.store(
                nowEnabled, std::memory_order_relaxed);
            PlayToggleCue(nowEnabled ? ToggleCue::On : ToggleCue::Off);
            Log("F11: configured world/skeletal/cinematic interpolation %s; "
                "camera, mouse, unlock, and first-person root settings remain "
                "unchanged.", nowEnabled ? "enabled" : "disabled");
            if (wasCapturing) {
                StartInterpolationAbSegment();
            }
        }
    }
    g_f11WasDown = f11IsDown;
}

void ResetPrediction(PredictionState& state, const void* source, double simulationTime,
                     double scaledTime, const Transform& transform) {
    state.initialized = true;
    state.sourceView = source;
    state.previousTime = simulationTime;
    state.currentTime = simulationTime;
    state.previousCaptureTime = scaledTime;
    state.currentCaptureTime = scaledTime;
    state.previous = transform;
    state.current = transform;
}

// Advances the camera history with this frame's raw renderer camera and
// evaluates it at the scaled presentation time; false leaves the raw camera.
// Position follows the simulation-time spacing of the two samples. Mouse look
// is applied once per game frame from input gathered in real time, so with
// realTimeTurn the rotation follows the scaled time between the frames that
// produced the samples instead: raw on every frame that ran a tick, and
// extrapolated only across frames that ran none. maximumInterval is the
// longest sample spacing that may be blended.
bool PredictCamera(PredictionState& state, const void* source, double scaledTime,
                   double simulationTime, const Transform& raw, bool realTimeTurn,
                   double maximumInterval, Transform& predicted, double& alpha) {
    if (!state.initialized || state.sourceView != source ||
        simulationTime < state.currentTime - kTimeEpsilon) {
        ResetPrediction(state, source, simulationTime, scaledTime, raw);
        return false;
    }

    if (simulationTime > state.currentTime + kTimeEpsilon) {
        const double interval = simulationTime - state.currentTime;
        if (g_teleportLog && &state == &g_prediction) {
            const bool teleported =
                TeleportedSince(ReadPlayerEntity(), g_cameraTeleportSince, 4);
            const double distance = PositionDistance(state.current, raw);
            const double angle = RotationDistanceDegrees(state.current, raw);
            NoteTeleportCheck(2, ReadPlayerEntity(), source, teleported,
                              distance > kMaximumPositionJump ||
                                  angle > kMaximumRotationJumpDegrees,
                              distance, angle, interval / kNativeSimulationStep);
        }
        if (interval > maximumInterval ||
            PositionDistance(state.current, raw) > kMaximumPositionJump ||
            RotationDistanceDegrees(state.current, raw) > kMaximumRotationJumpDegrees) {
            ResetPrediction(state, source, simulationTime, scaledTime, raw);
            return false;
        }
        state.previousTime = state.currentTime;
        state.previousCaptureTime = state.currentCaptureTime;
        state.previous = state.current;
        state.currentTime = simulationTime;
        state.currentCaptureTime = scaledTime;
        state.current = raw;
    }

    const double interval = state.currentTime - state.previousTime;
    if (!(interval > kTimeEpsilon) || interval > maximumInterval) {
        return false;
    }

    alpha = Clamp((scaledTime - state.previousTime) / interval,
                  kMinimumAlpha, kMaximumAlpha);
    double rotationAlpha = alpha;
    const double captureInterval = state.currentCaptureTime - state.previousCaptureTime;
    if (realTimeTurn && captureInterval > kTimeEpsilon) {
        rotationAlpha = Clamp((scaledTime - state.previousCaptureTime) / captureInterval,
                              kMinimumAlpha, kMaximumAlpha);
    }
    predicted.origin = {
        state.previous.origin.x +
            alpha * (state.current.origin.x - state.previous.origin.x),
        state.previous.origin.y +
            alpha * (state.current.origin.y - state.previous.origin.y),
        state.previous.origin.z +
            alpha * (state.current.origin.z - state.previous.origin.z),
    };
    const Quaternion previousRotation = MatrixToQuaternion(state.previous.axis);
    const Quaternion currentRotation = MatrixToQuaternion(state.current.axis);
    QuaternionToMatrix(SlerpUnclamped(previousRotation, currentRotation, rotationAlpha),
                       predicted.axis);
    return true;
}

// The real-time rule suits only a mouse-driven camera. Cutscenes, menus, and
// every other game-logic state keep the simulation-time rotation rule.
bool UseRealTimeTurnPrediction() {
    if (!g_realTimeTurnPrediction ||
        !g_realTimeTurnRuntimeEnabled.load(std::memory_order_relaxed)) {
        return false;
    }
    const GameLogicStackSnapshot stack = ReadGameLogicStack();
    return stack.valid && !stack.cinematic && stack.top == kGameLogicStateInGame;
}

void ToggleRealTimeTurnPrediction() {
    if (!g_realTimeTurnPrediction) {
        Log("Ctrl+Shift+F10: real-time turn prediction is disabled by configuration.");
        return;
    }
    const bool nowEnabled = !g_realTimeTurnRuntimeEnabled.load(std::memory_order_relaxed);
    g_realTimeTurnRuntimeEnabled.store(nowEnabled, std::memory_order_relaxed);
    Log("Ctrl+Shift+F10: camera rotation now uses the %s rule.",
        nowEnabled ? "real-time (mouse-look)" : "previous simulation-time");
}

bool IsWritableMemory(const void* address, std::size_t size) {
    if (!IsReadableMemory(address, size)) {
        return false;
    }
    MEMORY_BASIC_INFORMATION information{};
    if (VirtualQuery(address, &information, sizeof(information)) == 0) {
        return false;
    }
    const DWORD protection = information.Protect & 0xFF;
    return protection == PAGE_READWRITE || protection == PAGE_WRITECOPY;
}

// Drives the game's own frame spinner (the menu "Framerate Limiter") at
// MaxFPS instead of disabling it. The value is re-asserted every frame so the
// INI stays authoritative if the config load or the menu slider rewrites it;
// the saved config keeps its own string value.
void TryApplyEngineFrameLimiter() {
    if (g_maxFps <= 0 ||
        g_frameLimiterState.load(std::memory_order_relaxed) == 2) {
        return;
    }

    auto* cvar = reinterpret_cast<unsigned char*>(
        g_executableBase + g_layout->frameLimiterCvarRva);
    if (g_frameLimiterState.load(std::memory_order_relaxed) == 0) {
        const char* name = nullptr;
        if (g_layout->frameLimiterCvarRva != 0 &&
            IsReadableMemory(cvar + kCVarNameOffset, sizeof(name))) {
            memcpy(&name, cvar + kCVarNameOffset, sizeof(name));
            if (name == nullptr) {
                return;  // The cvar constructor has not run yet.
            }
        }
        if (name == nullptr ||
            !IsReadableMemory(name, sizeof(kFrameLimiterCvarName)) ||
            memcmp(name, kFrameLimiterCvarName, sizeof(kFrameLimiterCvarName)) != 0 ||
            !IsWritableMemory(cvar + kCVarIntegerOffset, 2 * sizeof(LONG))) {
            g_frameLimiterState.store(2, std::memory_order_relaxed);
            Log("The engine frame limiter (%s) was not found on the %s "
                "executable; MaxFPS was not applied and UnlockAbove120 "
                "behaves as configured.", kFrameLimiterCvarName, g_layout->name);
            return;
        }
        g_frameLimiterState.store(1, std::memory_order_relaxed);
        Log("Driving the engine frame limiter at MaxFPS=%d (%s=%.4f); "
            "com_disableFrameSpinning is left enabled. The limiter is skipped "
            "while V-Sync is on.", g_maxFps, kFrameLimiterCvarName,
            static_cast<double>(g_maxFps) / kFrameLimiterBaseFps);
    }

    const float target = static_cast<float>(g_maxFps) / kFrameLimiterBaseFps;
    auto* value = reinterpret_cast<volatile float*>(cvar + kCVarFloatOffset);
    if (*value != target) {
        *value = target;
        InterlockedExchange(reinterpret_cast<volatile LONG*>(cvar + kCVarIntegerOffset),
                            static_cast<LONG>(target));
    }
}

void TryUnlockAbove120() {
    if (!g_unlockAbove120 || g_unlockState.load(std::memory_order_relaxed) != 0) {
        return;
    }
    // The engine limiter needs the frame spinner; only fall back to disabling
    // it once MaxFPS is known to be unavailable.
    if (g_maxFps > 0 &&
        g_frameLimiterState.load(std::memory_order_relaxed) != 2) {
        return;
    }

    auto* frameSpinning = reinterpret_cast<volatile LONG*>(
        g_executableBase + g_layout->frameSpinningRva);
    auto* tripleBuffering = reinterpret_cast<volatile LONG*>(
        g_executableBase + g_layout->tripleBufferingRva);
    const LONG frameSpinningValue = *frameSpinning;
    const LONG tripleBufferingValue = *tripleBuffering;

    // Wait until both cvars contain their established initialized values.
    if ((frameSpinningValue != 0 && frameSpinningValue != 1) ||
        (tripleBufferingValue != 0 && tripleBufferingValue != 1)) {
        return;
    }
    if (tripleBufferingValue != 0) {
        int expected = 0;
        if (g_unlockState.compare_exchange_strong(expected, 2)) {
            Log("UnlockAbove120 was not applied because Triple Buffering is enabled.");
        }
        return;
    }

    InterlockedExchange(frameSpinning, 1);
    int expected = 0;
    if (g_unlockState.compare_exchange_strong(expected, 1)) {
        Log("Applied com_disableFrameSpinning=1; the external/driver limiter now controls FPS.");
    }
}

void TryStabilizeMouseSensitivity() {
    if (!g_stabilizeMouseSensitivity ||
        g_mouseStabilizationState.load(std::memory_order_relaxed) != 0) {
        return;
    }

    // Without the simulation-delta patch, the cvar's frame-time path would
    // reintroduce the FPS-dependent gain, so leave the game's choice alone.
    if (!g_mouseLookDeltaPatched) {
        return;
    }

    auto* fixMouseSensibility = reinterpret_cast<volatile LONG*>(
        g_executableBase + g_layout->fixMouseSensibilityRva);
    const LONG value = *fixMouseSensibility;

    // The game initializes this cached cvar to either 0 or 1. Do not write an
    // unexpected value: it may mean the cvar constructor has not run yet.
    if (value != 0 && value != 1) {
        return;
    }

    // g_fixMouseSensibility=1 selects the scaler patched to divide by the
    // simulation delta; the 0 path multiplies the turn by the frame's tick
    // count, so it speeds up below 120 FPS.
    int expected = 0;
    if (value == 1) {
        if (g_mouseStabilizationState.compare_exchange_strong(expected, 2)) {
            Log("Mouse sensitivity is stable: g_fixMouseSensibility=1 with the "
                "simulation-delta look scaling.");
        }
        return;
    }

    if (g_mouseStabilizationState.compare_exchange_strong(expected, 1)) {
        InterlockedExchange(fixMouseSensibility, 1);
        Log("Stabilized mouse sensitivity by applying g_fixMouseSensibility=1 with "
            "the simulation-delta look scaling.");
    }
}

void ApplyPrediction(void* destination, const void* source) {
    g_lastAlpha = std::numeric_limits<double>::quiet_NaN();
    TryApplyEngineFrameLimiter();
    TryUnlockAbove120();
    TryStabilizeMouseSensitivity();
    TryInstallOverlayPresentHook();
    UpdateForcedBloodEffect();
    UpdateSlowMotionKey();
    SyncFpsFixCvars();
    const bool f10IsDown = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    const bool controlIsDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool altIsDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    const bool shiftIsDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    if (f10IsDown && !g_f10WasDown && controlIsDown && altIsDown) {
        CycleScreenParticleMode();
    } else if (f10IsDown && !g_f10WasDown && controlIsDown && shiftIsDown) {
        ToggleRealTimeTurnPrediction();
    } else if (f10IsDown && !g_f10WasDown && controlIsDown && g_overlay) {
        ToggleDevGui();
    } else if (f10IsDown && !g_f10WasDown && altIsDown) {
        ToggleForcedBloodEffect();
    } else if (f10IsDown && !g_f10WasDown) {
        const bool nowEnabled = !g_enabled.load(std::memory_order_relaxed);
        g_enabled.store(nowEnabled, std::memory_order_relaxed);
        g_prediction.initialized = false;
        PlayToggleCue(nowEnabled ? ToggleCue::On : ToggleCue::Off);
        Log("F10: high-FPS camera and first-person prediction %s.",
            nowEnabled ? "enabled" : "disabled");
    }
    g_f10WasDown = f10IsDown;
    HandleInterpolationAbControls();
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return;
    }

    auto* game = *reinterpret_cast<unsigned char**>(g_executableBase + g_layout->gamePointerRva);
    if (game == nullptr || *reinterpret_cast<std::uintptr_t*>(game) !=
                               g_executableBase + g_layout->gameVtable.rva) {
        g_prediction.initialized = false;
        return;
    }

    unsigned char* clock = game + kClockOffset;
    double scaledTime = 0.0;
    double simulationTime = 0.0;
    memcpy(&scaledTime, clock + kScaledTimeOffset, sizeof(scaledTime));
    memcpy(&simulationTime, clock + kSimulationTimeOffset, sizeof(simulationTime));

    const Transform raw = ReadTransform(destination);
    if (!std::isfinite(scaledTime) || !std::isfinite(simulationTime) ||
        !IsFinite(raw) || !OriginsAreDuplicated(destination)) {
        g_prediction.initialized = false;
        return;
    }

    Transform predicted{};
    double alpha = 0.0;
    if (!PredictCamera(g_prediction, source, scaledTime, simulationTime, raw,
                       UseRealTimeTurnPrediction(),
                       kMaximumStateInterval * SampleIntervalScale(), predicted,
                       alpha)) {
        return;
    }
    g_lastAlpha = alpha;
    if (IsFinite(predicted)) {
        WriteTransform(destination, predicted);
    }
}


// ---------------------------------------------------------------------------
// Automated A/B schedule (Diagnostics/AutoABSchedule). Once gameplay has been
// ticking for a warm-up period it cycles through fixed interpolation profiles,
// records one probe segment per profile and round (interleaved so drift
// cancels), logs a summary table, and can close the game window. It only
// flips the same runtime switches the F11 hotkeys use; no input is simulated.
// ---------------------------------------------------------------------------

struct AutoAbProfile {
    const char* name;
    bool transforms;
    bool skeletons;
    bool source;
    bool camera;
    bool hands;
};

// "unlock only" also turns off camera prediction (F10) and the first-person
// root correction (Shift+F11), leaving the FPS unlock and measurement.
constexpr std::array<AutoAbProfile, 7> kAutoAbProfiles = {{
    {"off", false, false, true, true, true},
    {"transforms source", true, false, true, true, true},
    {"transforms per-draw", true, false, false, true, true},
    {"skeletons only", false, true, true, true, true},
    {"all source", true, true, true, true, true},
    {"all per-draw", true, true, false, true, true},
    {"unlock only", false, false, true, false, false},
}};
constexpr std::size_t kAutoAbDefaultProfileCount = 6;
std::vector<std::size_t> g_autoAbProfileOrder;
constexpr double kAutoAbGameplayWarmupSeconds = 10.0;
constexpr double kAutoAbSettleSeconds = 1.0;

struct AutoAbResult {
    std::size_t profile = 0;
    int round = 0;
    double fps = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double modelMs = 0.0;
    double poseMs = 0.0;
    double flushMs = 0.0;
    double writesPerFrame = 0.0;
    std::uint64_t frames = 0;
};

enum class AutoAbPhase { WaitingForGameplay, Settling, Recording, Done };

struct AutoAbState {
    AutoAbPhase phase = AutoAbPhase::WaitingForGameplay;
    std::uint64_t phaseStart = 0;
    std::uint64_t gameplayStart = 0;
    double lastSimulationTime = 0.0;
    std::size_t step = 0;
    std::vector<AutoAbResult> results;
};

AutoAbState g_autoAb;

double AutoAbSeconds(std::uint64_t from, std::uint64_t to) {
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    return static_cast<double>(to - from) / static_cast<double>(frequency.QuadPart);
}

void ApplyAutoAbProfile(const AutoAbProfile& profile) {
    g_enabled.store(profile.camera, std::memory_order_relaxed);
    if (!profile.camera) {
        g_prediction.initialized = false;
    }
    g_firstPersonHandsRuntimeEnabled.store(profile.hands, std::memory_order_relaxed);
    g_transformInterpolationRuntimeEnabled.store(profile.transforms,
                                                 std::memory_order_relaxed);
    g_skeletalInterpolationRuntimeEnabled.store(profile.skeletons,
                                                std::memory_order_relaxed);
    if (g_sourceLevelInstalled && g_sourceLevelWrites) {
        g_sourceLevelRuntimeEnabled.store(profile.source, std::memory_order_relaxed);
    }
}

AutoAbResult CaptureAutoAbResult(std::size_t profile, int round) {
    AutoAbResult result{};
    result.profile = profile;
    result.round = round;
    const InterpolationAbProbeState& probe = g_interpolationAbProbe;
    result.frames = probe.sampledFrames;
    if (probe.sampledFrames == 0 || !(probe.sampledSeconds > 0.0)) {
        return result;
    }
    const double frames = static_cast<double>(probe.sampledFrames);
    result.fps = frames / probe.sampledSeconds;
    result.p50 = InterpolationAbPercentile(0.50);
    result.p95 = InterpolationAbPercentile(0.95);
    result.p99 = InterpolationAbPercentile(0.99);
    const InterpolationAbCounterSnapshot now = CaptureInterpolationAbCounters();
    const InterpolationAbCounterSnapshot& start = probe.countersAtStart;
    const double ticksPerMs = static_cast<double>(probe.frequency.QuadPart) / 1000.0;
    const auto plugin = [&](std::uint64_t total, std::uint64_t totalStart,
                            std::uint64_t engine, std::uint64_t engineStart) {
        const double value = static_cast<double>(CounterDelta(total, totalStart)) -
                             static_cast<double>(CounterDelta(engine, engineStart));
        return std::max(0.0, value) / ticksPerMs / frames;
    };
    result.modelMs = plugin(now.renderModelHookTicks, start.renderModelHookTicks,
                            now.renderModelOriginalTicks, start.renderModelOriginalTicks);
    result.poseMs = plugin(now.skeletalHookTicks, start.skeletalHookTicks,
                           now.skeletalOriginalTicks, start.skeletalOriginalTicks);
    result.flushMs = plugin(now.sourceFlushTicks, start.sourceFlushTicks,
                            now.sourceFlushOriginalTicks, start.sourceFlushOriginalTicks);
    result.writesPerFrame =
        static_cast<double>(CounterDelta(now.sourceWrites, start.sourceWrites)) / frames;
    return result;
}

BOOL CALLBACK AutoAbCloseWindow(HWND window, LPARAM) {
    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId == GetCurrentProcessId() && IsWindowVisible(window) &&
        GetWindow(window, GW_OWNER) == nullptr) {
        PostMessageW(window, WM_CLOSE, 0, 0);
    }
    return TRUE;
}

void LogAutoAbSummary() {
    Log("Auto A/B summary (%d rounds x %zu profiles, %d s segments; plugin ms are "
        "per frame across all threads):", g_autoAbRounds, g_autoAbProfileOrder.size(),
        g_autoAbSegmentSeconds);
    Log("  %-20s round  frames     FPS   p50ms  p95ms  p99ms  model   pose  flush  "
        "writes/f", "profile");
    for (const AutoAbResult& r : g_autoAb.results) {
        Log("  %-20s %5d %7llu %7.1f %7.3f %6.3f %6.3f %6.3f %6.3f %6.3f %8.1f",
            kAutoAbProfiles[r.profile].name, r.round,
            static_cast<unsigned long long>(r.frames), r.fps, r.p50, r.p95, r.p99,
            r.modelMs, r.poseMs, r.flushMs, r.writesPerFrame);
    }
    for (std::size_t profile : g_autoAbProfileOrder) {
        double fps = 0.0, p99 = 0.0, model = 0.0, pose = 0.0, flush = 0.0;
        int count = 0;
        for (const AutoAbResult& r : g_autoAb.results) {
            if (r.profile == profile && r.frames != 0) {
                fps += r.fps; p99 += r.p99; model += r.modelMs; pose += r.poseMs;
                flush += r.flushMs; ++count;
            }
        }
        if (count != 0) {
            Log("  mean %-15s FPS %7.1f  p99 %6.3f ms  plugin model %.3f pose %.3f "
                "flush %.3f ms", kAutoAbProfiles[profile].name, fps / count,
                p99 / count, model / count, pose / count, flush / count);
        }
    }
}

void BuildAutoAbProfileOrder() {
    wchar_t path[MAX_PATH]{};
    BuildSiblingPath(path, MAX_PATH, L"d2-high-fps-fix.ini");
    wchar_t list[512]{};
    GetPrivateProfileStringW(L"Diagnostics", L"AutoABProfiles", L"", list, 512, path);
    char narrow[512]{};
    WideCharToMultiByte(CP_UTF8, 0, list, -1, narrow, sizeof(narrow), nullptr, nullptr);
    char* context = nullptr;
    for (char* token = strtok_s(narrow, ",", &context); token != nullptr;
         token = strtok_s(nullptr, ",", &context)) {
        while (*token == ' ') {
            ++token;
        }
        std::size_t length = strlen(token);
        while (length != 0 && token[length - 1] == ' ') {
            token[--length] = '\0';
        }
        bool found = false;
        for (std::size_t index = 0; index < kAutoAbProfiles.size(); ++index) {
            if (_stricmp(token, kAutoAbProfiles[index].name) == 0) {
                g_autoAbProfileOrder.push_back(index);
                found = true;
                break;
            }
        }
        if (!found && length != 0) {
            Log("Auto A/B: unknown profile '%s' in AutoABProfiles was ignored.", token);
        }
    }
    if (g_autoAbProfileOrder.empty()) {
        for (std::size_t index = 0; index < kAutoAbDefaultProfileCount; ++index) {
            g_autoAbProfileOrder.push_back(index);
        }
    }
    char names[512]{};
    for (std::size_t index : g_autoAbProfileOrder) {
        strcat_s(names, kAutoAbProfiles[index].name);
        strcat_s(names, "; ");
    }
    Log("Auto A/B profiles per round: %s", names);
}

void UpdateAutoAbSchedule(const PresentationContext& context) {
    if (!g_autoAbSchedule || !g_enableInterpolationAbProbe ||
        g_autoAb.phase == AutoAbPhase::Done || !context.valid) {
        return;
    }
    if (g_autoAbProfileOrder.empty()) {
        BuildAutoAbProfileOrder();
    }
    const std::uint64_t now = ReadPerformanceCounter();
    const std::size_t totalSteps =
        g_autoAbProfileOrder.size() * static_cast<std::size_t>(g_autoAbRounds);
    switch (g_autoAb.phase) {
        case AutoAbPhase::WaitingForGameplay: {
            const bool ticking = context.simulationTime > g_autoAb.lastSimulationTime;
            g_autoAb.lastSimulationTime = context.simulationTime;
            if (!ticking) {
                return;
            }
            if (g_autoAb.gameplayStart == 0) {
                g_autoAb.gameplayStart = now;
                Log("Auto A/B: gameplay detected; starting in %.0f s.",
                    kAutoAbGameplayWarmupSeconds);
                return;
            }
            if (AutoAbSeconds(g_autoAb.gameplayStart, now) < kAutoAbGameplayWarmupSeconds) {
                return;
            }
            if (g_interpolationAbProbe.capturing) {
                StopInterpolationAbSegment("Auto A/B takeover");
            }
            g_autoAb.step = 0;
            ApplyAutoAbProfile(kAutoAbProfiles[g_autoAbProfileOrder[0]]);
            g_autoAb.phase = AutoAbPhase::Settling;
            g_autoAb.phaseStart = now;
            return;
        }
        case AutoAbPhase::Settling:
            if (AutoAbSeconds(g_autoAb.phaseStart, now) < kAutoAbSettleSeconds) {
                return;
            }
            Log("Auto A/B step %zu/%zu: %s (round %zu).", g_autoAb.step + 1, totalSteps,
                kAutoAbProfiles[g_autoAbProfileOrder[g_autoAb.step %
                                                     g_autoAbProfileOrder.size()]].name,
                g_autoAb.step / g_autoAbProfileOrder.size() + 1);
            StartInterpolationAbSegment();
            g_autoAb.phase = AutoAbPhase::Recording;
            g_autoAb.phaseStart = now;
            return;
        case AutoAbPhase::Recording: {
            if (AutoAbSeconds(g_autoAb.phaseStart, now) <
                kAbProbeWarmupSeconds + static_cast<double>(g_autoAbSegmentSeconds)) {
                return;
            }
            const std::size_t profile =
                g_autoAbProfileOrder[g_autoAb.step % g_autoAbProfileOrder.size()];
            g_autoAb.results.push_back(CaptureAutoAbResult(
                profile, static_cast<int>(g_autoAb.step / g_autoAbProfileOrder.size()) + 1));
            StopInterpolationAbSegment("Auto A/B step complete");
            ++g_autoAb.step;
            if (g_autoAb.step >= totalSteps) {
                ApplyAutoAbProfile(kAutoAbProfiles[4]);  // everything back on
                g_autoAb.phase = AutoAbPhase::Done;
                LogAutoAbSummary();
                if (g_autoAbQuitWhenDone) {
                    Log("Auto A/B: done; closing the game window.");
                    EnumWindows(AutoAbCloseWindow, 0);
                }
                return;
            }
            ApplyAutoAbProfile(kAutoAbProfiles[
                g_autoAbProfileOrder[g_autoAb.step % g_autoAbProfileOrder.size()]]);
            g_autoAb.phase = AutoAbPhase::Settling;
            g_autoAb.phaseStart = now;
            return;
        }
        case AutoAbPhase::Done:
            return;
    }
}

extern "C" void* __fastcall HookCopyView(void* destination, const void* source) {
    void* result = g_originalCopyView(destination, source);
    const Transform rawCamera = ReadTransform(destination);
    NoteCameraCutCopyView(source, rawCamera);
    UpdateClockTimeScaleMonitor();
    ApplyPrediction(destination, source);
    PublishRenderCorrection(rawCamera, ReadTransform(destination));
    NoteCameraOrigins(rawCamera, ReadTransform(destination));
    RefreshScreenParticlesForCamera(ReadTransform(destination));
    PublishPresentationContext();
    PresentationContext probeContext{};
    if (ReadPresentationContext(probeContext)) {
        NoteSimulationTime(probeContext.simulationTime);
        UpdateAdaptiveInterpolationGate(probeContext);
        RecordInterpolationAbFrame(probeContext);
        UpdateAutoAbSchedule(probeContext);
    }
    PublishTelemetry(source, destination);
    return result;
}

std::uintptr_t AlignUp(std::uintptr_t value, std::uintptr_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

void* AllocateExecutableInRange(std::uintptr_t lowest, std::uintptr_t highest) {
    SYSTEM_INFO systemInfo{};
    GetSystemInfo(&systemInfo);
    const std::uintptr_t allocationGranularity = systemInfo.dwAllocationGranularity;
    const std::uintptr_t systemMinimum =
        reinterpret_cast<std::uintptr_t>(systemInfo.lpMinimumApplicationAddress);
    const std::uintptr_t systemMaximum =
        reinterpret_cast<std::uintptr_t>(systemInfo.lpMaximumApplicationAddress);
    const std::uintptr_t minimum = std::max(systemMinimum, lowest);
    const std::uintptr_t maximum = std::min(systemMaximum, highest);

    std::uintptr_t cursor = minimum;
    while (cursor < maximum) {
        MEMORY_BASIC_INFORMATION information{};
        if (VirtualQuery(reinterpret_cast<void*>(cursor), &information,
                         sizeof(information)) == 0) {
            break;
        }
        const std::uintptr_t regionBase = reinterpret_cast<std::uintptr_t>(information.BaseAddress);
        const std::uintptr_t regionEnd = regionBase + information.RegionSize;
        if (information.State == MEM_FREE) {
            const std::uintptr_t candidate = AlignUp(regionBase, allocationGranularity);
            if (candidate < regionEnd && candidate + 0x1000 <= maximum) {
                void* allocation = VirtualAlloc(reinterpret_cast<void*>(candidate), 0x1000,
                                                MEM_RESERVE | MEM_COMMIT,
                                                PAGE_EXECUTE_READWRITE);
                if (allocation != nullptr) {
                    return allocation;
                }
            }
        }
        if (regionEnd <= cursor) {
            break;
        }
        cursor = regionEnd;
    }
    return nullptr;
}

void* AllocateRelayNear(std::uintptr_t callsite) {
    const std::uintptr_t reach = 0x70000000ULL;
    return AllocateExecutableInRange(callsite > reach ? callsite - reach : 0, callsite + reach);
}

// SizeOfImage of the main executable (0 if the headers do not parse).
std::uintptr_t ExecutableImageSize() {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_executableBase);
    if (dos == nullptr || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return 0;
    }
    const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        g_executableBase + static_cast<std::uintptr_t>(dos->e_lfanew));
    return headers->Signature == IMAGE_NT_SIGNATURE ? headers->OptionalHeader.SizeOfImage : 0;
}

// Hook trampolines replay a function's first bytes and then jump back, so
// they unwind exactly like that function's prologue. Any stack walk that
// lands in one (an exception from a callee, a profiler's sample) needs unwind
// data for it, so trampolines are allocated above the executable (dynamic
// function table RVAs are unsigned 32-bit from the image base) and get a
// RUNTIME_FUNCTION that reuses the function's own UNWIND_INFO: offsets in the
// trampoline equal offsets in the original prologue.
constexpr std::size_t kTrampolineUnwindOffset = 0x800;  // table slot in the trampoline page

unsigned char* AllocateHookTrampoline() {
    const std::uintptr_t imageSize = ExecutableImageSize();
    if (imageSize == 0) {
        return nullptr;
    }
    return static_cast<unsigned char*>(AllocateExecutableInRange(
        g_executableBase + imageSize, g_executableBase + 0x7FFF0000ULL));
}

void RegisterTrampolineUnwind(unsigned char* trampoline, const unsigned char* entry,
                              const char* description) {
    DWORD64 imageBase = 0;
    const PRUNTIME_FUNCTION function =
        RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(entry), &imageBase, nullptr);
    const std::uintptr_t entryRva = reinterpret_cast<std::uintptr_t>(entry) - g_executableBase;
    const std::uintptr_t trampolineRva = reinterpret_cast<std::uintptr_t>(trampoline) - g_executableBase;
    if (function == nullptr || imageBase != g_executableBase || function->BeginAddress != entryRva ||
        reinterpret_cast<std::uintptr_t>(trampoline) < g_executableBase ||
        trampolineRva + 0x1000 > 0xFFFFFFFFULL) {
        Log("The %s trampoline has no unwind data (no matching function entry).", description);
        return;
    }
    auto* table = reinterpret_cast<RUNTIME_FUNCTION*>(trampoline + kTrampolineUnwindOffset);
    table->BeginAddress = static_cast<DWORD>(trampolineRva);
    table->EndAddress = static_cast<DWORD>(trampolineRva + kTrampolineUnwindOffset);
    table->UnwindData = function->UnwindData;
    if (!RtlAddFunctionTable(table, 1, g_executableBase)) {
        Log("The %s trampoline has no unwind data (RtlAddFunctionTable failed).", description);
    }
}

void WriteAbsoluteIndirectJump(unsigned char* destination, const void* target) {
    destination[0] = 0xFF;
    destination[1] = 0x25;
    memset(destination + 2, 0, 4);
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(target);
    memcpy(destination + 6, &address, sizeof(address));
}

// ---------------------------------------------------------------------------
// Source-level world-transform layer (SourceLevelTransforms).
//
// The game thread writes each entity's origin/axis/scale into its render model
// and calls MarkDirty (render-model vtable +0x28) once per 120 Hz tick. Once
// per rendered frame the render-world flush (idRenderWorldLocal vtable +0xD8)
// runs Commit for every dirty model, rebuilding the world matrix at +0x20 and
// its inverse at +0xA0. The per-view cull job then copies +0x20 into the
// previous-matrix slot +0x60 and builds the view/MVP matrices from it.
//
// Phase A (SourceLevelWrites=0) only observes MarkDirty and the flush. Phase B
// (SourceLevelWrites=1) samples each committed matrix after the flush returns
// and, before any view job runs, overwrites +0x20/+0xA0 with the presentation
// blend. The cull job then derives +0x60 and the MVP from it, so no per-draw
// correction is needed. Entity transforms, origin/axis/scale fields, and the
// bounds that gameplay reads back are never modified.
// ---------------------------------------------------------------------------

using RenderWorldFlushFn = void(__fastcall*)(void*, std::uintptr_t);
using RenderModelMarkDirtyFn = void(__fastcall*)(void*, std::uintptr_t);
RenderWorldFlushFn g_originalRenderWorldFlush = nullptr;
RenderModelMarkDirtyFn g_originalRenderModelMarkDirty = nullptr;

struct SourceLevelDiagnostics {
    std::atomic<std::uint64_t> markDirtyCalls{0};
    std::atomic<std::uint64_t> markDirtyTransform{0};
    std::atomic<std::uint64_t> markDirtyOffFlushThread{0};
    std::atomic<std::uint64_t> dirtyOverflows{0};
    std::atomic<std::uint64_t> rendererFirstAfterFlush{0};
    std::atomic<std::uint64_t> rendererFirstBeforeFlush{0};
    std::atomic<std::uint64_t> rendererCallsDuringFlush{0};
    std::atomic<std::uint64_t> assemblyMarkDirty{0};
    std::atomic<std::uint64_t> assemblyMarkDirtyTransform{0};
    std::atomic<std::uint64_t> partMarkDirtyTransform{0};
    std::atomic<std::uint64_t> dirtyLockContended{0};
};

// Counters only touched by the flush thread.
struct SourceLevelCounters {
    std::uint64_t flushCalls = 0;
    std::uint64_t flushesWithTick = 0;
    std::uint64_t uniqueDirty = 0;
    std::uint64_t foreignWorldDirty = 0;
    std::uint64_t flushEngineTicks = 0;
    std::uint64_t flushPluginTicks = 0;
    std::uint64_t tracksCreated = 0;
    std::uint64_t samples = 0;
    std::uint64_t holds = 0;
    std::uint64_t writes = 0;
    std::uint64_t restores = 0;
    std::uint64_t drops = 0;
    std::uint64_t deadTracks = 0;
    std::uint64_t staleTracks = 0;
    std::uint64_t ineligible = 0;
    std::uint64_t capacityMisses = 0;
    std::uint64_t jumpSnaps = 0;
    std::uint64_t intervalSnaps = 0;
    std::uint64_t sameTimeSnaps = 0;
    std::uint64_t timeResets = 0;
    std::uint64_t nonRigid = 0;
    std::uint64_t activeTracks = 0;
    std::uint64_t activePartTracks = 0;
    std::uint64_t linkedCandidates = 0;
    std::uint64_t linkedTracksCreated = 0;
    std::uint64_t handsDirty = 0;
    std::uint64_t firstCommits = 0;
    std::uint64_t handsTracksCreated = 0;
    std::uint64_t handsWrites = 0;
    std::uint64_t activeHandsTracks = 0;
};

SourceLevelDiagnostics g_sourceDiagnostics;
SourceLevelCounters g_sourceCounters;

struct SourceLevelDiagnosticsSnapshot {
    std::uint64_t serial = 0;
    std::uint64_t markDirtyCalls = 0;
    std::uint64_t markDirtyTransform = 0;
    std::uint64_t markDirtyOffFlushThread = 0;
    std::uint64_t dirtyOverflows = 0;
    std::uint64_t rendererFirstAfterFlush = 0;
    std::uint64_t rendererFirstBeforeFlush = 0;
    std::uint64_t rendererCallsDuringFlush = 0;
    std::uint64_t assemblyMarkDirty = 0;
    std::uint64_t assemblyMarkDirtyTransform = 0;
    std::uint64_t partMarkDirtyTransform = 0;
    std::uint64_t dirtyLockContended = 0;
    std::uint64_t poseLockContended = 0;
    SourceLevelCounters plain{};
};

std::atomic<DWORD> g_sourceFlushThreadId{0};
std::atomic<DWORD> g_sourceRendererThreadId{0};
std::atomic<std::uint64_t> g_sourceLastFlushSerial{0};
std::atomic<std::uint64_t> g_sourceLastRendererSerial{0};
std::atomic<bool> g_sourceFlushInProgress{false};
double g_sourceLastFlushSimulationTime = std::numeric_limits<double>::quiet_NaN();
std::uint64_t g_sourceLastLogCounter = 0;
SourceLevelDiagnosticsSnapshot g_sourceLastLogSnapshot{};
bool g_sourceHasLogSnapshot = false;

SRWLOCK g_sourceDirtyLock = SRWLOCK_INIT;
// Each entry records the world the model belonged to at MarkDirty time, while
// the model was certainly alive, so the flush never reads a model that may
// have been deleted since.
// The handle lets the flush look the model up in the world's live list without
// touching the model, and the generation drops entries from before a level change.
struct SourceDirtyEntry {
    void* model;
    void* world;
    std::uint32_t deferrals;
    std::uint16_t handle;
    std::uint64_t generation;
};

// What a flush may look up: the model pointer is only an identity until the
// world's live list confirms it.
struct SourceDirtyModel {
    void* model;
    std::uint16_t handle;
};

// World generation. Several render worlds can be alive and flush in turn. A
// world is known from its first flush until the engine frees it (FreeWorld or
// the world destructor, hooked below), so a level change is the first flush of
// a world that is not known. No timers: the engine says when a world is gone.
// Engine pointers stored across frames record the generation and are ignored
// once it has moved on.
std::atomic<std::uint64_t> g_sourceWorldGeneration{1};

SRWLOCK g_sourceWorldsLock = SRWLOCK_INIT;
std::array<void*, 8> g_sourceWorlds{};

// Flush thread. Returns true when this flush starts a new generation.
bool NoteSourceWorldFlush(void* world) {
    bool changed = false;
    bool full = false;
    AcquireSRWLockExclusive(&g_sourceWorldsLock);
    if (std::find(g_sourceWorlds.begin(), g_sourceWorlds.end(), world) ==
        g_sourceWorlds.end()) {
        changed = true;
        const auto empty = std::find(g_sourceWorlds.begin(), g_sourceWorlds.end(), nullptr);
        if (empty != g_sourceWorlds.end()) {
            *empty = world;
        } else {
            full = true;
        }
    }
    ReleaseSRWLockExclusive(&g_sourceWorldsLock);
    if (changed) {
        g_sourceWorldGeneration.fetch_add(1, std::memory_order_acq_rel);
    }
    if (full) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 16) {
            Log("ERROR: render world %p flushed while 8 other worlds are known and none was "
                "freed through FreeWorld or the world destructor; a world free path is not "
                "hooked.", world);
        }
    }
    return changed;
}

// Any thread. The engine freed this world: it is no longer known.
void ForgetSourceWorld(const void* world) {
    AcquireSRWLockExclusive(&g_sourceWorldsLock);
    for (void*& known : g_sourceWorlds) {
        if (known == world) {
            known = nullptr;
        }
    }
    ReleaseSRWLockExclusive(&g_sourceWorldsLock);
}

// True when the world has flushed and has not been freed since.
bool SourceWorldKnown(const void* world) {
    if (world == nullptr) {
        return false;
    }
    AcquireSRWLockShared(&g_sourceWorldsLock);
    const bool known = std::find(g_sourceWorlds.begin(), g_sourceWorlds.end(), world) !=
                       g_sourceWorlds.end();
    ReleaseSRWLockShared(&g_sourceWorldsLock);
    return known;
}

// Entries of another world wait for that world's flush, one per model. When
// the engine frees that world the generation moves on and they are dropped.
std::vector<SourceDirtyEntry> g_sourceDirty;
std::vector<SourceDirtyEntry> g_sourceDirtyPending;
std::vector<SourceDirtyEntry> g_sourceDirtyDeferred;
std::vector<SourceDirtyModel> g_sourceDirtyScratch;
bool g_sourceDirtyOverflowed = false;

struct SourceTrack {
    void* model = nullptr;
    void* world = nullptr;
    const void* owner = nullptr;
    const void* modelAsset = nullptr;
    std::uintptr_t vtable = 0;
    std::uint16_t handle = 0;
    double previousTime = 0.0;
    double currentTime = 0.0;
    Matrix4 previous{};
    Matrix4 current{};
    Matrix4 currentInverse{};
    // What the model's +0x20 holds unless the engine committed it again.
    Matrix4 expected{};
    std::uint64_t lastFlushSerial = 0;
    std::uint32_t idleTicks = 0;
    bool hasPair = false;
    bool dirty = false;
    bool fresh = false;
    bool assemblyPart = false;
    // First-person (depth-hacked) model corrected to the predicted camera.
    bool hands = false;
    // Screen particle (camera blood and similar): its particles are emitted
    // in world space at the tick camera, so like the hands it is moved by the
    // camera correction instead of being interpolated.
    bool screenParticle = false;
    // Mode 2: the emitter pose (+0x1860 origin, +0x186C axis) the engine last
    // placed, and what this track wrote there.
    std::array<float, 12> poseBase{};
    std::array<float, 12> poseExpected{};
    int screenMode = 0;
    // TeleportLog: last teleport serial checked, and whether the owner was
    // teleported (idEntity::Teleport_r) between the two samples of the pair.
    std::uint64_t teleportSince = 0;
    bool pairTeleported = false;
};

std::array<SourceTrack, kSourceTrackCapacity> g_sourceTracks{};

bool SourceLevelWritesSelected() {
    return g_sourceLevelInstalled && g_sourceLevelWrites &&
           g_sourceLevelRuntimeEnabled.load(std::memory_order_relaxed);
}

bool SourceLevelWritesActive() {
    return SourceLevelWritesSelected() && RuntimeTransformInterpolationEnabled() &&
           (g_interpolateWorldTransforms || g_interpolateCinematicTransforms);
}

void ObserveSourceLevelRendererCall() {
    if (g_sourceFlushInProgress.load(std::memory_order_acquire)) {
        g_sourceDiagnostics.rendererCallsDuringFlush.fetch_add(
            1, std::memory_order_relaxed);
    }
    const std::uint64_t serial = g_presentationSerial.load(std::memory_order_acquire);
    std::uint64_t last = g_sourceLastRendererSerial.load(std::memory_order_relaxed);
    if (serial == last ||
        !g_sourceLastRendererSerial.compare_exchange_strong(
            last, serial, std::memory_order_relaxed)) {
        return;
    }
    g_sourceRendererThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
    if (g_sourceLastFlushSerial.load(std::memory_order_acquire) == serial) {
        g_sourceDiagnostics.rendererFirstAfterFlush.fetch_add(
            1, std::memory_order_relaxed);
    } else {
        g_sourceDiagnostics.rendererFirstBeforeFlush.fetch_add(
            1, std::memory_order_relaxed);
    }
}

std::size_t SourceTrackHash(const void* model) {
    std::uintptr_t value = reinterpret_cast<std::uintptr_t>(model) >> 4;
    value ^= value >> 17;
    value *= static_cast<std::uintptr_t>(0x9E3779B97F4A7C15ULL);
    return static_cast<std::size_t>(value >> 7) & (kSourceTrackCapacity - 1);
}

SourceTrack* FindSourceTrack(const void* model) {
    const std::size_t base = SourceTrackHash(model);
    for (std::size_t probe = 0; probe < kSourceTrackProbeLimit; ++probe) {
        SourceTrack& track = g_sourceTracks[(base + probe) & (kSourceTrackCapacity - 1)];
        if (track.model == model) {
            return &track;
        }
    }
    return nullptr;
}

// Occupied slots, so per-flush work scales with tracked models instead of the
// table capacity. A slot is listed at most once; dropped tracks are removed
// lazily by CompactSourceTrackList.
std::vector<std::uint32_t> g_sourceActive;
std::array<bool, kSourceTrackCapacity> g_sourceListed{};

SourceTrack* CreateSourceTrack(void* model) {
    const std::size_t base = SourceTrackHash(model);
    for (std::size_t probe = 0; probe < kSourceTrackProbeLimit; ++probe) {
        const std::size_t index = (base + probe) & (kSourceTrackCapacity - 1);
        SourceTrack& track = g_sourceTracks[index];
        if (track.model == nullptr) {
            track = {};
            track.model = model;
            if (!g_sourceListed[index]) {
                g_sourceListed[index] = true;
                g_sourceActive.push_back(static_cast<std::uint32_t>(index));
            }
            return &track;
        }
    }
    return nullptr;
}

void CompactSourceTrackList() {
    std::size_t kept = 0;
    for (std::uint32_t index : g_sourceActive) {
        if (g_sourceTracks[index].model != nullptr) {
            g_sourceActive[kept++] = index;
        } else {
            g_sourceListed[index] = false;
        }
    }
    g_sourceActive.resize(kept);
}

// Resolves the world's model-pointer array once per flush. A model is alive
// and owned by this world exactly when array[handle] still points at it.
struct SourceWorldView {
    void* world = nullptr;
    void* const* models = nullptr;
    std::uint32_t modelCount = 0;
};

bool SourceModelRegistered(const SourceWorldView& view, const void* model,
                           std::uint16_t handle) {
    if (view.models == nullptr) {
        return false;
    }
    return handle < view.modelCount && view.models[handle] == model;
}

void WriteSourceMatrices(SourceTrack& track, const Matrix4& matrix,
                         const Matrix4& inverse) {
    auto* bytes = static_cast<unsigned char*>(track.model);
    WriteMatrix(bytes, kRenderModelMatrixOffset, matrix);
    WriteMatrix(bytes, kRenderModelInverseMatrixOffset, inverse);
    track.expected = matrix;
}

bool MatricesBitwiseEqual(const Matrix4& left, const Matrix4& right) {
    return memcmp(&left, &right, sizeof(left)) == 0;
}

bool SourceHandsSelected() {
    return SourceLevelWritesSelected() && g_sourceLevelHands;
}

bool SourceHandsActive() {
    return SourceHandsSelected() && RuntimeFirstPersonHandsEnabled();
}

// Writes the engine's committed matrices back (when ours are still in place)
// and forgets the track.
void RestoreScreenParticlePose(SourceTrack& track);

void RestoreAndDropSourceTrack(SourceTrack& track, bool registered) {
    if (registered && track.screenParticle && track.screenMode == 2) {
        RestoreScreenParticlePose(track);
        track = {};
        ++g_sourceCounters.drops;
        return;
    }
    if (registered && !track.fresh) {
        const Matrix4 raw = ReadMatrix(static_cast<const unsigned char*>(track.model),
                                       kRenderModelMatrixOffset);
        if (MatricesBitwiseEqual(raw, track.expected) &&
            !MatricesBitwiseEqual(raw, track.current)) {
            WriteSourceMatrices(track, track.current, track.currentInverse);
            ++g_sourceCounters.restores;
        }
    }
    track = {};
    ++g_sourceCounters.drops;
}

void CollectSourceDirtyModels(void* world, std::vector<SourceDirtyModel>& output,
                              bool& overflowed) {
    g_sourceDirtyPending.clear();
    AcquireSRWLockExclusive(&g_sourceDirtyLock);
    g_sourceDirtyPending.swap(g_sourceDirty);
    overflowed = g_sourceDirtyOverflowed;
    g_sourceDirtyOverflowed = false;
    ReleaseSRWLockExclusive(&g_sourceDirtyLock);

    // Models of another world wait for that world's flush.
    g_sourceDirtyDeferred.clear();
    output.clear();
    const std::uint64_t generation = g_sourceWorldGeneration.load(std::memory_order_acquire);
    for (const SourceDirtyEntry& entry : g_sourceDirtyPending) {
        if (entry.world == world) {
            output.push_back({entry.model, entry.handle});
        } else if (entry.world != nullptr && entry.generation == generation) {
            g_sourceDirtyDeferred.push_back({entry.model, entry.world, entry.deferrals + 1,
                                             entry.handle, entry.generation});
        }
    }
    // One deferred entry per model, the latest handle.
    std::reverse(g_sourceDirtyDeferred.begin(), g_sourceDirtyDeferred.end());
    std::stable_sort(g_sourceDirtyDeferred.begin(), g_sourceDirtyDeferred.end(),
                     [](const SourceDirtyEntry& left, const SourceDirtyEntry& right) {
                         return std::less<void*>{}(left.model, right.model);
                     });
    g_sourceDirtyDeferred.erase(
        std::unique(g_sourceDirtyDeferred.begin(), g_sourceDirtyDeferred.end(),
                    [](const SourceDirtyEntry& left, const SourceDirtyEntry& right) {
                        return left.model == right.model;
                    }),
        g_sourceDirtyDeferred.end());
    // One entry per model. Stable, reversed first: the latest handle wins.
    std::reverse(output.begin(), output.end());
    std::stable_sort(output.begin(), output.end(),
                     [](const SourceDirtyModel& left, const SourceDirtyModel& right) {
                         return std::less<void*>{}(left.model, right.model);
                     });
    output.erase(std::unique(output.begin(), output.end(),
                             [](const SourceDirtyModel& left, const SourceDirtyModel& right) {
                                 return left.model == right.model;
                             }),
                 output.end());
    g_sourceCounters.foreignWorldDirty += g_sourceDirtyDeferred.size();
    if (!g_sourceDirtyDeferred.empty()) {
        AcquireSRWLockExclusive(&g_sourceDirtyLock);
        for (const SourceDirtyEntry& entry : g_sourceDirtyDeferred) {
            if (g_sourceDirty.size() < kSourceDirtyCapacity) {
                g_sourceDirty.push_back(entry);
            }
        }
        ReleaseSRWLockExclusive(&g_sourceDirtyLock);
    }
}

bool ResolveSourceWorldView(void* world, SourceWorldView& view) {
    view.world = world;
    view.models = nullptr;
    void* const* models = nullptr;
    if (world == nullptr) {
        return false;
    }
    memcpy(&models, static_cast<unsigned char*>(world) + kRenderWorldModelArrayOffset,
           sizeof(models));
    std::uint32_t packedCount = 0;
    memcpy(&packedCount, static_cast<unsigned char*>(world) + kRenderWorldModelCountOffset,
           sizeof(packedCount));
    const std::uint32_t count =
        std::min<std::uint32_t>(packedCount & 0x00FFFFFFU, 0x10000U);
    if (count == 0 || models == nullptr) {
        return false;
    }
    view.models = models;
    view.modelCount = count;
    return true;
}

// Same test as IsPlayerDepthHackObject without the VirtualQuery; only used on
// models known to be alive (registered or dirtied this tick).
bool SourceModelIsFirstPerson(const void* model) {
    float depthHack = 0.0f;
    memcpy(&depthHack, static_cast<const unsigned char*>(model) + kRenderModelDepthHackOffset,
           sizeof(depthHack));
    return std::isfinite(depthHack) && depthHack > 0.0f && depthHack < 100.0f;
}

bool IsSourceExactModelType(const void* model, std::uintptr_t& vtable) {
    memcpy(&vtable, model, sizeof(vtable));
    return vtable == g_executableBase + g_layout->renderModelStaticVtable.rva ||
           vtable == g_executableBase + g_layout->skinnedModelVtable.rva;
}

// A model is only tracked once it commits a second time within this many
// flushes. Level loads commit every model once; without this they would fill
// the track table for a few ticks and push moving models out.
constexpr std::size_t kSourcePendingCapacity = 16384;
constexpr std::uint64_t kSourcePendingWindowFlushes = 120;

struct SourcePendingEntry {
    const void* model = nullptr;
    std::uint64_t flush = 0;
};

std::array<SourcePendingEntry, kSourcePendingCapacity> g_sourcePending{};
std::uint64_t g_sourceFlushSerial = 0;

// Returns true when the model has committed before within the window.
bool SourceModelCommittedRecently(const void* model) {
    SourcePendingEntry& entry =
        g_sourcePending[SourceTrackHash(model) & (kSourcePendingCapacity - 1)];
    const bool recent = entry.model == model &&
                        g_sourceFlushSerial - entry.flush <= kSourcePendingWindowFlushes;
    entry.model = model;
    entry.flush = g_sourceFlushSerial;
    return recent;
}

// handle was read while the model was alive; the model itself is not touched
// until the world's live list confirms that it still is.
SourceTrack* RegisterSourceDirtyModel(const SourceWorldView& view, void* model,
                                      std::uint16_t handle, bool worldActive,
                                      bool handsActive) {
    SourceTrack* existing = FindSourceTrack(model);
    if (existing != nullptr) {
        if (existing->world == view.world &&
            SourceModelRegistered(view, model, existing->handle)) {
            existing->dirty = true;
            return existing;
        }
        // Deleted, or its address now belongs to something else.
        *existing = {};
        ++g_sourceCounters.deadTracks;
    }
    if (!SourceModelRegistered(view, model, handle)) {
        ++g_sourceCounters.ineligible;
        return nullptr;
    }
    if (!SourceModelCommittedRecently(model)) {
        ++g_sourceCounters.firstCommits;
        return nullptr;
    }
    if (model == nullptr) {
        return nullptr;
    }
    const void* owner = nullptr;
    const void* modelAsset = nullptr;
    std::uintptr_t vtable = 0;
    bool hands = false;
    if (SourceModelIsFirstPerson(model)) {
        // First-person (depth-hacked) models follow the predicted camera
        // instead of being interpolated between ticks.
        if (!handsActive || !IsSourceExactModelType(model, vtable)) {
            ++g_sourceCounters.ineligible;
            return nullptr;
        }
        hands = true;
    } else {
        bool cinematic = false;
        if (!worldActive ||
            !IsEligibleWorldRenderModel(model, owner, vtable, modelAsset, cinematic)) {
            ++g_sourceCounters.ineligible;
            return nullptr;
        }
    }
    SourceTrack* track = CreateSourceTrack(model);
    if (track == nullptr) {
        ++g_sourceCounters.capacityMisses;
        return nullptr;
    }
    track->world = view.world;
    track->handle = handle;
    track->vtable = vtable;
    track->owner = owner;
    track->modelAsset = modelAsset;
    track->fresh = true;
    track->dirty = true;
    track->hands = hands;
    track->assemblyPart =
        static_cast<const unsigned char*>(model)[kRenderModelAssemblyPartOffset] == 1;
    ++g_sourceCounters.tracksCreated;
    if (hands) {
        ++g_sourceCounters.handsTracksCreated;
    }
    return track;
}

void RegisterSourceDirtyModels(const SourceWorldView& view,
                               const std::vector<SourceDirtyModel>& dirty,
                               bool worldActive, bool handsActive) {
    for (const SourceDirtyModel& entry : dirty) {
        void* const model = entry.model;
        if (SourceModelRegistered(view, model, entry.handle) &&
            SourceModelIsFirstPerson(model)) {
            ++g_sourceCounters.handsDirty;
        }
        if (RegisterSourceDirtyModel(view, model, entry.handle, worldActive, handsActive) ==
            nullptr) {
            continue;
        }
        // The flush commits the linked model with its owner's flags without
        // a MarkDirty of its own, so it is offered here as a candidate. A
        // linked model the engine did not recommit only produces a hold.
        void* linked = nullptr;
        memcpy(&linked, static_cast<unsigned char*>(model) + kRenderModelLinkedModelOffset,
               sizeof(linked));
        if (linked == nullptr || linked == model) {
            continue;
        }
        ++g_sourceCounters.linkedCandidates;
        const SourceTrack* const linkedTrack = FindSourceTrack(linked);
        const bool known = linkedTrack != nullptr;
        // An untracked linked model's handle has to come from the model. Its
        // owner is alive and links it, and the live list still has the last word.
        std::uint16_t linkedHandle = 0;
        if (known) {
            linkedHandle = linkedTrack->handle;
        } else if (linked != nullptr) {
            memcpy(&linkedHandle, static_cast<unsigned char*>(linked) + kRenderModelHandleOffset,
                   sizeof(linkedHandle));
        } else {
            continue;
        }
        if (RegisterSourceDirtyModel(view, linked, linkedHandle, worldActive, handsActive) !=
                nullptr &&
            !known) {
            ++g_sourceCounters.linkedTracksCreated;
        }
    }
}

// Returns false when the pair must not be blended (interval, rigidity, jump).
// TeleportLog, once per new pair: judges the pair with the jump thresholds
// whatever its interval (a slow test run would otherwise hide every check
// behind the 0.050 s limit) and records the interval separately.
void NoteSourcePairForTeleportLog(const SourceTrack& track) {
    const double interval = track.currentTime - track.previousTime;
    if (!(interval > kTimeEpsilon) || track.hands) {
        return;
    }
    if (interval > kMaximumWorldStateInterval) {
        NoteWorldIntervalSnap(interval, track.pairTeleported);
    }
    Transform previousTransform{};
    Transform currentTransform{};
    double previousScale = 1.0;
    double currentScale = 1.0;
    bool previousReflected = false;
    bool currentReflected = false;
    if (!ReadWorldTransform(track.previous, previousTransform, previousScale,
                            previousReflected) ||
        !ReadWorldTransform(track.current, currentTransform, currentScale,
                            currentReflected)) {
        return;
    }
    const double distance = PositionDistance(previousTransform, currentTransform);
    const double angle = RotationDistanceDegrees(previousTransform, currentTransform);
    const bool jump = distance > kMaximumWorldPositionJump ||
                      angle > kMaximumWorldRotationJumpDegrees ||
                      currentScale / previousScale > 1.10 ||
                      previousScale / currentScale > 1.10;
    NoteTeleportCheck(0, track.owner, track.model, track.pairTeleported, jump, distance, angle,
                      currentScale / previousScale);
}

bool SourcePairBlendable(const SourceTrack& track, double intervalScale) {
    const double interval = track.currentTime - track.previousTime;
    // Slow motion lengthens ticks by intervalScale, as in the per-draw path;
    // without it every slow-motion pair was rejected and models stepped.
    if (!(interval > kTimeEpsilon) || interval > kMaximumWorldStateInterval * intervalScale) {
        ++g_sourceCounters.intervalSnaps;
        return false;
    }
    Transform previousTransform{};
    Transform currentTransform{};
    double previousScale = 1.0;
    double currentScale = 1.0;
    bool previousReflected = false;
    bool currentReflected = false;
    if (!ReadWorldTransform(track.previous, previousTransform, previousScale,
                            previousReflected) ||
        !ReadWorldTransform(track.current, currentTransform, currentScale,
                            currentReflected) ||
        previousReflected != currentReflected) {
        ++g_sourceCounters.nonRigid;
        return false;
    }
    const double distance = PositionDistance(previousTransform, currentTransform);
    const double angle = RotationDistanceDegrees(previousTransform, currentTransform);
    const bool jump = distance > kMaximumWorldPositionJump ||
                      angle > kMaximumWorldRotationJumpDegrees ||
                      currentScale / previousScale > 1.10 ||
                      previousScale / currentScale > 1.10;
    if (jump) {
        ++g_sourceCounters.jumpSnaps;
        return false;
    }
    return true;
}

void UpdateSourceTrack(SourceTrack& track, const PresentationContext& context,
                       std::uint64_t& writes) {
    auto* bytes = static_cast<unsigned char*>(track.model);
    const Matrix4 raw = ReadMatrix(bytes, kRenderModelMatrixOffset);
    const bool committed = track.dirty || track.fresh ||
                           !MatricesBitwiseEqual(raw, track.expected);
    track.dirty = false;
    track.lastFlushSerial = context.serial;

    if (track.fresh) {
        track.fresh = false;
        track.previous = raw;
        track.current = raw;
        track.currentInverse = ReadMatrix(bytes, kRenderModelInverseMatrixOffset);
        track.expected = raw;
        track.previousTime = context.simulationTime;
        track.currentTime = context.simulationTime;
        track.hasPair = false;
        track.idleTicks = 0;
        track.teleportSince = CurrentTeleportSerial();
        track.pairTeleported = false;
        return;
    }

    if (context.simulationTime < track.currentTime - kTimeEpsilon) {
        // Time went backwards (load or restart): start over from what the
        // model holds now.
        if (committed) {
            track.current = raw;
            track.currentInverse = ReadMatrix(bytes, kRenderModelInverseMatrixOffset);
        }
        track.previous = track.current;
        track.previousTime = context.simulationTime;
        track.currentTime = context.simulationTime;
        track.hasPair = false;
        ++g_sourceCounters.timeResets;
    } else if (context.simulationTime > track.currentTime + kTimeEpsilon) {
        track.pairTeleported =
            g_teleportLog && TeleportedSince(track.model, track.teleportSince, 1);
        track.previous = track.current;
        track.previousTime = track.currentTime;
        if (committed) {
            track.current = raw;
            track.currentInverse = ReadMatrix(bytes, kRenderModelInverseMatrixOffset);
            track.idleTicks = 0;
            ++g_sourceCounters.samples;
        } else {
            // Not committed this tick: the entity's committed state is still
            // the last committed matrix.
            ++track.idleTicks;
            ++g_sourceCounters.holds;
        }
        track.currentTime = context.simulationTime;
        track.hasPair = true;
        if (g_teleportLog) {
            NoteSourcePairForTeleportLog(track);
        }
    } else if (committed && !MatricesBitwiseEqual(raw, track.current)) {
        // A second commit for the same simulation time is a discontinuity.
        track.current = raw;
        track.currentInverse = ReadMatrix(bytes, kRenderModelInverseMatrixOffset);
        track.previous = raw;
        track.hasPair = false;
        track.idleTicks = 0;
        ++g_sourceCounters.sameTimeSnaps;
    }
    if (committed) {
        track.expected = raw;
    }

    Matrix4 output = track.current;
    Matrix4 outputInverse = track.currentInverse;
    bool blended = false;
    if (track.hasPair) {
        if (!SourcePairBlendable(track, context.intervalScale)) {
            track.hasPair = false;
        } else {
            const double interval = track.currentTime - track.previousTime;
            const double targetTime = Clamp(context.scaledTime, track.previousTime,
                                            track.currentTime + kNativeSimulationStep);
            const double alpha =
                PresentBehindActive(context.intervalScale)
                    ? PresentBehindAlpha(context.scaledTime - context.presentDelay, track.previousTime,
                                         track.currentTime)
                    : (targetTime - track.previousTime) / interval;
            Matrix4 target{};
            Matrix4 targetInverse{};
            if (InterpolateWorldMatrices(track.previous, track.current, alpha, target) &&
                InvertAffineTransform(target, targetInverse) &&
                WorldMatricesDiffer(target, track.current)) {
                output = target;
                outputInverse = targetInverse;
                blended = true;
            }
        }
    }

    // The model currently holds `raw`. Write only when the presentation
    // matrix differs from it.
    if (!MatricesBitwiseEqual(raw, output)) {
        WriteSourceMatrices(track, output, outputInverse);
        ++writes;
        if (blended) {
            ++g_sourceCounters.writes;
        } else {
            ++g_sourceCounters.restores;
        }
    }

    if (!blended && track.idleTicks >= kSourceIdleTicksBeforeDrop) {
        // The model holds its committed matrix; nothing remains to restore.
        track = {};
        ++g_sourceCounters.drops;
    }
}

// First-person models: the committed matrix is attached to the raw camera of
// the last tick; the camera-correction delta published by the view-copy hook
// re-attaches it to the predicted camera, exactly as the per-draw path did.
// The cull job then copies last frame's corrected matrix into +0x60.
void UpdateSourceHandsTrack(SourceTrack& track, const PresentationContext& context,
                            std::uint64_t& writes) {
    auto* bytes = static_cast<unsigned char*>(track.model);
    const Matrix4 raw = ReadMatrix(bytes, kRenderModelMatrixOffset);
    const bool committed = track.dirty || track.fresh ||
                           !MatricesBitwiseEqual(raw, track.expected);
    track.dirty = false;
    track.fresh = false;
    track.lastFlushSerial = context.serial;
    if (committed) {
        track.current = raw;
        track.currentInverse = ReadMatrix(bytes, kRenderModelInverseMatrixOffset);
        track.expected = raw;
    }

    Matrix4 output = track.current;
    Matrix4 outputInverse = track.currentInverse;
    RenderCorrectionState correction{};
    bool corrected = false;
    // A model moving relative to the camera (the held weapon following the
    // animated hand) is interpolated relative to the camera, like the per-draw
    // path does, while the first-person skeletal layer runs.
    Matrix4 presented{};
    Matrix4 previousPresented{};
    Matrix4 presentedInverse{};
    if (ReadRenderCorrection(correction) && g_interpolateFirstPersonSkeletons &&
        RuntimeSkeletalInterpolationEnabled() &&
        EvaluateFirstPersonAttachment(track.model, track.vtable, track.current, correction,
                                      context, presented, previousPresented) &&
        InvertAffineTransform(presented, presentedInverse) && IsFinite(presented) &&
        IsFinite(presentedInverse)) {
        output = presented;
        outputInverse = presentedInverse;
        corrected = true;
        g_firstPersonTransformDiagnostics.adjusted.fetch_add(1, std::memory_order_relaxed);
    } else if (ReadRenderCorrection(correction)) {
        const Matrix4 candidate = MultiplyMatrices4(correction.currentDelta, track.current);
        const Matrix4 candidateInverse =
            MultiplyMatrices4(track.currentInverse, correction.currentInverseDelta);
        if (IsFinite(candidate) && IsFinite(candidateInverse)) {
            output = candidate;
            outputInverse = candidateInverse;
            corrected = true;
        }
    }
    if (!MatricesBitwiseEqual(raw, output)) {
        WriteSourceMatrices(track, output, outputInverse);
        ++writes;
        if (corrected) {
            ++g_sourceCounters.handsWrites;
        } else {
            ++g_sourceCounters.restores;
        }
    }
}

// Screen particles (Interpolation/ScreenParticleCorrection). A particle
// system flagged as a screen particle (flag 0x40 at +0x24; camera blood uses
// it) is placed every tick by 0x227190 at the game camera plus
// pm_screenParticleOffset along its forward axis, by writing that pose into its
// render model's +0x1860/+0x186C; the particles are emitted in world space and
// the model's +0x20 commits as identity. With the predicted camera they would
// lag the view by the prediction and snap every tick, and their motion vectors
// would follow the camera, so after the flush the model's +0x20/+0xA0 take the
// camera correction (predicted * inverse(tick)), exactly as the first-person
// hands do. 0x227190 is wrapped to collect the models of such systems.
constexpr std::uintptr_t kSteamParticleUpdateRva = 0x227190;
constexpr std::size_t kSteamParticleUpdateHookLength = 18;
constexpr unsigned char kSteamParticleUpdateBytes[kSteamParticleUpdateHookLength] = {
    0x48, 0x89, 0x74, 0x24, 0x10,
    0x57,
    0x48, 0x83, 0xEC, 0x60,
    0x41, 0x0F, 0xB6, 0x81, 0x54, 0x01, 0x00, 0x00,
};
constexpr std::size_t kParticleSystemModelOffset = 0x08;
constexpr std::size_t kParticleSystemFlagsOffset = 0x24;
constexpr unsigned char kParticleSystemScreenFlag = 0x40;
constexpr std::size_t kScreenParticleCapacity = 32;
using ParticleUpdateFn = std::uint64_t(__fastcall*)(void*, float, void*, void*);
ParticleUpdateFn g_originalParticleUpdate = nullptr;
std::atomic<int> g_screenParticleMode{3};
bool g_screenParticleHookInstalled = false;

struct ScreenParticleEntry {
    void* model = nullptr;
    std::uint64_t seenCounter = 0;
};
SRWLOCK g_screenParticleLock = SRWLOCK_INIT;
std::array<ScreenParticleEntry, kScreenParticleCapacity> g_screenParticles{};

void CorrectEmitterPoseNow(unsigned char* model, void* placementContext);

// The predicted camera of the frame being prepared (published by the camera
// hook), for the screen-particle correction.
SRWLOCK g_cameraOriginLock = SRWLOCK_INIT;
Transform g_outputCamera{};
bool g_outputCameraValid = false;

void NoteCameraOrigins(const Transform& raw, const Transform& output) {
    (void)raw;
    AcquireSRWLockExclusive(&g_cameraOriginLock);
    g_outputCamera = output;
    g_outputCameraValid = IsFinite(output);
    ReleaseSRWLockExclusive(&g_cameraOriginLock);
}

extern "C" std::uint64_t __fastcall HookParticleUpdate(void* system, float deltaTime,
                                                       void* third, void* fourth) {
    const std::uint64_t result = g_originalParticleUpdate(system, deltaTime, third, fourth);
    const auto* bytes = static_cast<const unsigned char*>(system);
    if ((bytes[kParticleSystemFlagsOffset] & kParticleSystemScreenFlag) == 0) {
        return result;
    }
    void* model = nullptr;
    memcpy(&model, bytes + kParticleSystemModelOffset, sizeof(model));
    if (model == nullptr) {
        return result;
    }
    if (g_screenParticleMode.load(std::memory_order_relaxed) == 3 && SourceHandsActive()) {
        CorrectEmitterPoseNow(static_cast<unsigned char*>(model), fourth);
    }
    const std::uint64_t now = ReadPerformanceCounter();
    AcquireSRWLockExclusive(&g_screenParticleLock);
    ScreenParticleEntry* slot = nullptr;
    ScreenParticleEntry* oldest = &g_screenParticles[0];
    for (ScreenParticleEntry& entry : g_screenParticles) {
        if (entry.model == model) {
            slot = &entry;
            break;
        }
        if (entry.seenCounter < oldest->seenCounter) {
            oldest = &entry;
        }
    }
    if (slot == nullptr) {
        slot = oldest;
        slot->model = model;
    }
    slot->seenCounter = now;
    ReleaseSRWLockExclusive(&g_screenParticleLock);
    return result;
}

// True when the particle update placed this model as a screen particle within
// the last quarter second.
bool ScreenParticleSeenRecently(const void* model) {
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const std::uint64_t now = ReadPerformanceCounter();
    bool seen = false;
    AcquireSRWLockShared(&g_screenParticleLock);
    for (const ScreenParticleEntry& entry : g_screenParticles) {
        if (entry.model == model) {
            seen = now - entry.seenCounter < static_cast<std::uint64_t>(frequency.QuadPart / 4);
            break;
        }
    }
    ReleaseSRWLockShared(&g_screenParticleLock);
    return seen;
}

// Creates hands-style tracks for this world's recently placed screen
// particles (the flush only offers models that were marked dirty).
void RegisterScreenParticleModels(const SourceWorldView& view) {
    void* models[kScreenParticleCapacity]{};
    std::size_t count = 0;
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const std::uint64_t now = ReadPerformanceCounter();
    AcquireSRWLockShared(&g_screenParticleLock);
    for (const ScreenParticleEntry& entry : g_screenParticles) {
        if (entry.model != nullptr &&
            now - entry.seenCounter < static_cast<std::uint64_t>(frequency.QuadPart / 4)) {
            models[count++] = entry.model;
        }
    }
    ReleaseSRWLockShared(&g_screenParticleLock);
    for (std::size_t index = 0; index < count; ++index) {
        void* model = models[index];
        SourceTrack* existing = FindSourceTrack(model);
        if (existing != nullptr) {
            if (!existing->screenParticle) {
                // Previously tracked as something else: hand it over. Only a
                // model this world still lists may be written to.
                RestoreAndDropSourceTrack(
                    *existing, existing->world == view.world &&
                                   SourceModelRegistered(view, model, existing->handle));
            } else {
                continue;
            }
        }
        if (model == nullptr) {
            continue;
        }
        std::uint16_t handle = 0;
        memcpy(&handle, static_cast<unsigned char*>(model) + kRenderModelHandleOffset,
               sizeof(handle));
        if (!SourceModelRegistered(view, model, handle)) {
            continue;  // Another world, or not registered yet.
        }
        SourceTrack* track = CreateSourceTrack(model);
        if (track == nullptr) {
            ++g_sourceCounters.capacityMisses;
            continue;
        }
        std::uintptr_t vtable = 0;
        memcpy(&vtable, model, sizeof(vtable));
        track->world = view.world;
        track->handle = handle;
        track->vtable = vtable;
        track->fresh = true;
        track->dirty = true;
        track->hands = true;
        track->screenParticle = true;
        track->screenMode = g_screenParticleMode.load(std::memory_order_relaxed);
        static bool logged = false;
        if (!logged) {
            logged = true;
            Log("Screen particles: correcting a screen-particle model to the predicted "
                "camera (first seen at serial %llu).",
                static_cast<unsigned long long>(g_presentationSerial.load()));
        }
    }
}

constexpr std::size_t kRenderModelOriginOffset = 0x1860;
constexpr std::size_t kRenderModelAxisOffset = 0x186C;

void ReadEmitterPose(const unsigned char* model, std::array<float, 12>& pose) {
    memcpy(pose.data(), model + kRenderModelOriginOffset, 3 * sizeof(float));
    memcpy(pose.data() + 3, model + kRenderModelAxisOffset, 9 * sizeof(float));
}

void WriteEmitterPose(unsigned char* model, const std::array<float, 12>& pose) {
    memcpy(model + kRenderModelOriginOffset, pose.data(), 3 * sizeof(float));
    memcpy(model + kRenderModelAxisOffset, pose.data() + 3, 9 * sizeof(float));
}

void RestoreScreenParticlePose(SourceTrack& track) {
    auto* bytes = static_cast<unsigned char*>(track.model);
    std::array<float, 12> raw{};
    ReadEmitterPose(bytes, raw);
    if (raw == track.poseExpected && raw != track.poseBase) {
        WriteEmitterPose(bytes, track.poseBase);
        ++g_sourceCounters.restores;
    }
}

// Mode 2: moves the particle system's emitter pose (origin/axis, from which the
// particle geometry is built) by the camera correction. The pose is laid out
// as Commit (0x1095F0) uses it: matrix column j is axis row j, column 3 the
// origin.
void UpdateScreenParticlePoseTrack(SourceTrack& track, std::uint64_t& writes) {
    auto* bytes = static_cast<unsigned char*>(track.model);
    std::array<float, 12> raw{};
    ReadEmitterPose(bytes, raw);
    if (track.fresh || raw != track.poseExpected) {
        track.poseBase = raw;  // placed again by the particle update
    }
    track.fresh = false;
    track.dirty = false;
    RenderCorrectionState correction{};
    if (!ReadRenderCorrection(correction)) {
        if (raw != track.poseBase) {
            WriteEmitterPose(bytes, track.poseBase);
            ++g_sourceCounters.restores;
        }
        track.poseExpected = track.poseBase;
        return;
    }
    const std::array<float, 12>& base = track.poseBase;
    Matrix4 pose{};
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            pose.values[row * 4 + column] = base[3 + column * 3 + row];
        }
        pose.values[row * 4 + 3] = base[row];
    }
    pose.values[15] = 1.0f;
    const Matrix4 corrected = MultiplyMatrices4(correction.currentDelta, pose);
    if (!IsFinite(corrected)) {
        return;
    }
    std::array<float, 12> output{};
    for (int row = 0; row < 3; ++row) {
        output[row] = corrected.values[row * 4 + 3];
        for (int column = 0; column < 3; ++column) {
            output[3 + column * 3 + row] = corrected.values[row * 4 + column];
        }
    }
    if (output != raw) {
        WriteEmitterPose(bytes, output);
        ++writes;
        ++g_sourceCounters.handsWrites;
    }
    track.poseExpected = output;
}

// Mode 3: the placement (0x227190) runs once per rendered frame on a job
// thread and rewrites the emitter pose from the unpredicted camera, after the
// flush, so the pose is corrected right after the placement instead.
bool WriteCorrectedEmitterPose(unsigned char* model, const std::array<float, 12>& base,
                               const Matrix4& delta, std::array<float, 12>* written = nullptr);

struct ScreenParticlePlacement {
    void* model = nullptr;
    Transform used{};
    std::array<float, 12> base{};
    std::array<float, 12> written{};
    std::uint64_t placedCounter = 0;  // QPC time of the placement
    void* world = nullptr;
    std::uint16_t handle = 0;
    std::uint64_t generation = 0;
};
SRWLOCK g_screenPlacementLock = SRWLOCK_INIT;
std::array<ScreenParticlePlacement, 8> g_screenPlacements{};

// A placement is only re-corrected shortly after the engine made it: the
// engine places a live screen particle every rendered frame, so an older entry
// means the particle system is gone, possibly freed with its level. Its model
// pointer must not be touched again (a level change freed one while it was
// still listed, and the next camera frame read the freed model).
constexpr double kScreenPlacementMaxAgeSeconds = 0.1;

// Forgets every screen-particle model pointer, for when the particle systems
// that own them are torn down (level unload, camera blood shutdown).
void ClearScreenParticleState(const char* reason) {
    bool hadEntries = false;
    AcquireSRWLockExclusive(&g_screenPlacementLock);
    for (ScreenParticlePlacement& placement : g_screenPlacements) {
        hadEntries = hadEntries || placement.model != nullptr;
        placement = ScreenParticlePlacement{};
    }
    ReleaseSRWLockExclusive(&g_screenPlacementLock);
    AcquireSRWLockExclusive(&g_screenParticleLock);
    for (ScreenParticleEntry& entry : g_screenParticles) {
        hadEntries = hadEntries || entry.model != nullptr;
        entry = ScreenParticleEntry{};
    }
    ReleaseSRWLockExclusive(&g_screenParticleLock);
    static std::atomic<int> logged{0};
    if (hadEntries && logged.fetch_add(1) < 8) {
        Log("Screen particles: forgot the listed screen-particle models (%s).", reason);
    }
}

// The placement reads its camera from [context+0x128] (origin via vtable
// +0x20, axis via +0x30; 0x21DC00) on the same call, and it runs on a job
// thread at a point in the frame that does not line up with the camera hook,
// so a published "predicted * inverse(raw)" delta can belong to another tick.
// Instead the pose is re-expressed relative to the camera the placement used
// and put on the latest predicted camera: pose' = predicted * inverse(used) * pose.
void CorrectEmitterPoseNow(unsigned char* model, void* placementContext) {
    if (placementContext == nullptr) {
        return;
    }
    void* camera = nullptr;
    memcpy(&camera, static_cast<unsigned char*>(placementContext) + 0x128, sizeof(camera));
    if (camera == nullptr) {
        return;
    }
    using VectorGetter = const float*(__fastcall*)(void*);
    void** vtable = *static_cast<void***>(camera);
    const float* usedOrigin = reinterpret_cast<VectorGetter>(vtable[0x20 / sizeof(void*)])(camera);
    const float* usedAxis = reinterpret_cast<VectorGetter>(vtable[0x30 / sizeof(void*)])(camera);
    if (usedOrigin == nullptr || usedAxis == nullptr) {
        return;
    }
    Transform used{};
    used.origin = {usedOrigin[0], usedOrigin[1], usedOrigin[2]};
    memcpy(used.axis, usedAxis, sizeof(used.axis));
    Transform predicted{};
    bool havePredicted = false;
    AcquireSRWLockShared(&g_cameraOriginLock);
    predicted = g_outputCamera;
    havePredicted = g_outputCameraValid;
    ReleaseSRWLockShared(&g_cameraOriginLock);
    Matrix4 delta{};
    Matrix4 inverseDelta{};
    if (!havePredicted || !BuildCameraCorrection(used, predicted, delta, inverseDelta)) {
        return;
    }
    std::array<float, 12> base{};
    ReadEmitterPose(model, base);
    std::array<float, 12> written = base;
    WriteCorrectedEmitterPose(model, base, delta, &written);
    AcquireSRWLockExclusive(&g_screenPlacementLock);
    ScreenParticlePlacement* slot = nullptr;
    for (ScreenParticlePlacement& placement : g_screenPlacements) {
        if (placement.model == model) {
            slot = &placement;
            break;
        }
        if (slot == nullptr && placement.model == nullptr) {
            slot = &placement;
        }
    }
    if (slot == nullptr) {
        slot = &g_screenPlacements[0];
    }
    slot->model = model;
    slot->used = used;
    slot->base = base;
    slot->written = written;
    slot->placedCounter = ReadPerformanceCounter();
    memcpy(&slot->world, model + kRenderModelWorldOffset, sizeof(slot->world));
    memcpy(&slot->handle, model + kRenderModelHandleOffset, sizeof(slot->handle));
    slot->generation = g_sourceWorldGeneration.load(std::memory_order_acquire);
    ReleaseSRWLockExclusive(&g_screenPlacementLock);
}

// Applies delta to an emitter pose laid out as Commit (0x1095F0) uses it and
// writes it.
bool WriteCorrectedEmitterPose(unsigned char* model, const std::array<float, 12>& base,
                               const Matrix4& delta, std::array<float, 12>* written) {
    Matrix4 pose{};
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            pose.values[row * 4 + column] = base[3 + column * 3 + row];
        }
        pose.values[row * 4 + 3] = base[row];
    }
    pose.values[15] = 1.0f;
    const Matrix4 corrected = MultiplyMatrices4(delta, pose);
    if (!IsFinite(corrected)) {
        return false;
    }
    std::array<float, 12> output{};
    for (int row = 0; row < 3; ++row) {
        output[row] = corrected.values[row * 4 + 3];
        for (int column = 0; column < 3; ++column) {
            output[3 + column * 3 + row] = corrected.values[row * 4 + column];
        }
    }
    WriteEmitterPose(model, output);
    if (written != nullptr) {
        *written = output;
    }
    return true;
}

// The placement runs before the camera hook of the frame it is drawn in, so a
// pose put on the latest predicted camera trails by one frame. The camera hook
// calls this after publishing the new predicted camera: each screen particle
// placed since is moved again from the camera it was placed with onto the
// camera now being rendered, unless the engine has placed it again meanwhile.
// True when the placed model is still listed by its own world. The world is
// only read while it is known (flushed, and not freed by the engine since), and
// the model itself is not touched.
enum class ScreenPlacementState { Live, OtherGeneration, WorldNotFlushed, NoWorldView, NotListed };

ScreenPlacementState ScreenPlacementModelLive(const ScreenParticlePlacement& placement) {
    if (placement.generation != g_sourceWorldGeneration.load(std::memory_order_acquire)) {
        return ScreenPlacementState::OtherGeneration;
    }
    if (!SourceWorldKnown(placement.world)) {
        return ScreenPlacementState::WorldNotFlushed;
    }
    SourceWorldView view{};
    if (!ResolveSourceWorldView(placement.world, view)) {
        return ScreenPlacementState::NoWorldView;
    }
    return SourceModelRegistered(view, placement.model, placement.handle)
        ? ScreenPlacementState::Live
        : ScreenPlacementState::NotListed;
}

// Counts per outcome, logged every 10 s while there are placements, so a drop
// of live particles shows up as drops without corrections.
void NoteScreenPlacementOutcome(ScreenPlacementState state) {
    static std::array<std::uint64_t, 5> counts{};  // camera thread only
    static std::uint64_t lastLog = 0;
    ++counts[static_cast<std::size_t>(state)];
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const std::uint64_t now = ReadPerformanceCounter();
    if (lastLog != 0 && now - lastLog < static_cast<std::uint64_t>(frequency.QuadPart) * 10) {
        return;
    }
    lastLog = now;
    LogVerbose("Screen particles: placements live=%llu; dropped untouched: generation=%llu "
        "world-not-flushed=%llu no-world-view=%llu not-listed=%llu (totals).",
        static_cast<unsigned long long>(counts[0]), static_cast<unsigned long long>(counts[1]),
        static_cast<unsigned long long>(counts[2]), static_cast<unsigned long long>(counts[3]),
        static_cast<unsigned long long>(counts[4]));
}

void RefreshScreenParticlesForCamera(const Transform& predicted) {
    if (g_screenParticleMode.load(std::memory_order_relaxed) != 3 || !SourceHandsActive()) {
        return;
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const std::uint64_t now = ReadPerformanceCounter();
    const auto maxAge = static_cast<std::uint64_t>(
        static_cast<double>(frequency.QuadPart) * kScreenPlacementMaxAgeSeconds);
    AcquireSRWLockExclusive(&g_screenPlacementLock);
    for (ScreenParticlePlacement& placement : g_screenPlacements) {
        if (placement.model == nullptr) {
            continue;
        }
        auto* model = static_cast<unsigned char*>(placement.model);
        if (now - placement.placedCounter > maxAge) {
            placement = ScreenParticlePlacement{};  // no longer placed: possibly freed
            continue;
        }
        if (ModelFreedSincePurge(placement.model)) {
            placement = ScreenParticlePlacement{};  // freed since the last flush
            continue;
        }
        const ScreenPlacementState state = ScreenPlacementModelLive(placement);
        NoteScreenPlacementOutcome(state);
        if (state != ScreenPlacementState::Live) {
            placement = ScreenParticlePlacement{};
            continue;
        }
        std::array<float, 12> current{};
        ReadEmitterPose(model, current);
        if (current != placement.written) {
            placement = ScreenParticlePlacement{};  // placed again, or reused
            continue;
        }
        Matrix4 delta{};
        Matrix4 inverseDelta{};
        if (BuildCameraCorrection(placement.used, predicted, delta, inverseDelta)) {
            WriteCorrectedEmitterPose(model, placement.base, delta, &placement.written);
        }
    }
    ReleaseSRWLockExclusive(&g_screenPlacementLock);
}

// Ctrl+Alt+F10 cycles ScreenParticleCorrection: off, model matrix, emitter
// pose after the flush, emitter pose at placement.
void CycleScreenParticleMode() {
    if (!g_screenParticleHookInstalled) {
        PlayToggleCue(ToggleCue::Unavailable);
        return;
    }
    const int next = (g_screenParticleMode.load(std::memory_order_relaxed) + 1) % 4;
    g_screenParticleMode.store(next, std::memory_order_relaxed);
    if (next == 0) {
        PlayToggleCue(ToggleCue::Off);
    } else {
        PlayProfileCue(next);
    }
    static const char* const kNames[] = {"off", "model matrix (+0x20)",
                                         "emitter pose after the flush",
                                         "emitter pose at placement"};
    Log("Ctrl+Alt+F10: screen-particle correction %s.", kNames[next]);
}

bool InstallScreenParticleHook() {
    if (g_screenParticleMode.load(std::memory_order_relaxed) == 0 ||
        g_layout != &kSteamLayout) {
        return false;
    }
    void* original = nullptr;
    if (!InstallInlineHook(kSteamParticleUpdateRva, kSteamParticleUpdateBytes,
                           kSteamParticleUpdateHookLength,
                           reinterpret_cast<const void*>(&HookParticleUpdate), &original,
                           "screen-particle update")) {
        g_screenParticleMode.store(0, std::memory_order_relaxed);
        return false;
    }
    g_originalParticleUpdate = reinterpret_cast<ParticleUpdateFn>(original);
    g_screenParticleHookInstalled = true;
    return true;
}

void ProcessSourceLevelTracks(void* world, const PresentationContext& context,
                              bool hasContext, const std::vector<SourceDirtyModel>& dirty) {
    SourceWorldView view{};
    if (!ResolveSourceWorldView(world, view)) {
        // Without the model array nothing can be validated; forget this
        // world's tracks without touching their models.
        for (std::uint32_t index : g_sourceActive) {
            SourceTrack& track = g_sourceTracks[index];
            if (track.model != nullptr && track.world == world) {
                track = {};
                ++g_sourceCounters.deadTracks;
            }
        }
        CompactSourceTrackList();
        return;
    }
    const bool worldActive = hasContext && SourceLevelWritesActive();
    const bool handsActive = hasContext && SourceHandsActive();

    ++g_sourceFlushSerial;
    RegisterSourceDirtyModels(view, dirty, worldActive, handsActive);
    if (handsActive && (g_screenParticleMode.load(std::memory_order_relaxed) == 1 ||
                        g_screenParticleMode.load(std::memory_order_relaxed) == 2)) {
        RegisterScreenParticleModels(view);
    }
    std::uint64_t writes = 0;
    std::uint64_t active = 0;
    std::uint64_t activeParts = 0;
    std::uint64_t activeHands = 0;
    for (std::uint32_t index : g_sourceActive) {
        SourceTrack& track = g_sourceTracks[index];
        if (track.model == nullptr) {
            continue;
        }
        if (track.world != world) {
            continue;  // its own world's flush checks it; a freed world drops it
        }
        std::uintptr_t vtable = 0;
        if (!SourceModelRegistered(view, track.model, track.handle) ||
            (memcpy(&vtable, track.model, sizeof(vtable)), vtable != track.vtable)) {
            // Deleted or replaced in this flush: never write to it again.
            track = {};
            ++g_sourceCounters.deadTracks;
            continue;
        }
        if (track.screenParticle &&
            (!ScreenParticleSeenRecently(track.model) ||
             track.screenMode != g_screenParticleMode.load(std::memory_order_relaxed))) {
            // The particle system stopped or the model went back to the pool.
            RestoreAndDropSourceTrack(track, true);
            continue;
        }
        if (!track.screenParticle && SourceModelIsFirstPerson(track.model) != track.hands) {
            // Switched between first-person and world rendering.
            RestoreAndDropSourceTrack(track, true);
            ++g_sourceCounters.ineligible;
            continue;
        }
        if (!(track.hands ? handsActive : worldActive)) {
            RestoreAndDropSourceTrack(track, true);
            continue;
        }
        // A lost dirty notification (overflow) is still caught by the
        // expected-matrix comparison in the update.
        if (track.screenParticle && track.screenMode == 2) {
            UpdateScreenParticlePoseTrack(track, writes);
        } else if (track.hands) {
            UpdateSourceHandsTrack(track, context, writes);
        } else {
            UpdateSourceTrack(track, context, writes);
        }
        if (track.model != nullptr) {
            ++active;
            if (track.assemblyPart) {
                ++activeParts;
            }
            if (track.hands) {
                ++activeHands;
            }
        }
    }
    CompactSourceTrackList();
    MaybeLogTeleportSummary(context.serial);
    g_sourceCounters.activeTracks = active;
    g_sourceCounters.activePartTracks = activeParts;
    g_sourceCounters.activeHandsTracks = activeHands;
    if (writes != 0) {
        if (g_enableInterpolationAbProbe) {
            g_abSourceWrites.fetch_add(writes, std::memory_order_relaxed);
        }
        int expected = 0;
        if (g_worldTransformRenderState.compare_exchange_strong(expected, 2)) {
            Log("Applied source-level transforms after the render-world flush "
                "(presentation serial %llu).",
                static_cast<unsigned long long>(context.serial));
        }
    }
}

SourceLevelDiagnosticsSnapshot CaptureSourceLevelDiagnostics(std::uint64_t serial) {
    SourceLevelDiagnosticsSnapshot snapshot{};
    snapshot.serial = serial;
    snapshot.markDirtyCalls =
        g_sourceDiagnostics.markDirtyCalls.load(std::memory_order_relaxed);
    snapshot.markDirtyTransform =
        g_sourceDiagnostics.markDirtyTransform.load(std::memory_order_relaxed);
    snapshot.markDirtyOffFlushThread =
        g_sourceDiagnostics.markDirtyOffFlushThread.load(std::memory_order_relaxed);
    snapshot.dirtyOverflows =
        g_sourceDiagnostics.dirtyOverflows.load(std::memory_order_relaxed);
    snapshot.rendererFirstAfterFlush =
        g_sourceDiagnostics.rendererFirstAfterFlush.load(std::memory_order_relaxed);
    snapshot.rendererFirstBeforeFlush =
        g_sourceDiagnostics.rendererFirstBeforeFlush.load(std::memory_order_relaxed);
    snapshot.rendererCallsDuringFlush =
        g_sourceDiagnostics.rendererCallsDuringFlush.load(std::memory_order_relaxed);
    snapshot.assemblyMarkDirty =
        g_sourceDiagnostics.assemblyMarkDirty.load(std::memory_order_relaxed);
    snapshot.assemblyMarkDirtyTransform =
        g_sourceDiagnostics.assemblyMarkDirtyTransform.load(std::memory_order_relaxed);
    snapshot.partMarkDirtyTransform =
        g_sourceDiagnostics.partMarkDirtyTransform.load(std::memory_order_relaxed);
    snapshot.dirtyLockContended =
        g_sourceDiagnostics.dirtyLockContended.load(std::memory_order_relaxed);
    snapshot.poseLockContended = g_skeletalLockContended.load(std::memory_order_relaxed);
    snapshot.plain = g_sourceCounters;
    return snapshot;
}

void MaybeLogSourceLevelDiagnostics(std::uint64_t serial) {
    LARGE_INTEGER frequency{};
    LARGE_INTEGER now{};
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0 ||
        !QueryPerformanceCounter(&now)) {
        return;
    }
    const std::uint64_t counter = static_cast<std::uint64_t>(now.QuadPart);
    if (!g_sourceHasLogSnapshot) {
        g_sourceLastLogSnapshot = CaptureSourceLevelDiagnostics(serial);
        g_sourceLastLogCounter = counter;
        g_sourceHasLogSnapshot = true;
        return;
    }
    if (counter - g_sourceLastLogCounter <
        static_cast<std::uint64_t>(frequency.QuadPart)) {
        return;
    }
    const SourceLevelDiagnosticsSnapshot current = CaptureSourceLevelDiagnostics(serial);
    const SourceLevelDiagnosticsSnapshot& last = g_sourceLastLogSnapshot;
    const auto delta = [](std::uint64_t later, std::uint64_t earlier) {
        return static_cast<unsigned long long>(CounterDelta(later, earlier));
    };
    const double seconds = static_cast<double>(counter - g_sourceLastLogCounter) /
                           static_cast<double>(frequency.QuadPart);
    const double ticksPerMillisecond = static_cast<double>(frequency.QuadPart) / 1000.0;
    const unsigned long long frames = delta(current.serial, last.serial);
    const unsigned long long flushes =
        delta(current.plain.flushCalls, last.plain.flushCalls);
    const double perFlush = flushes != 0 ? 1.0 / static_cast<double>(flushes) : 0.0;
    LogVerbose("Source-level %.2fs: frames=%llu flushes=%llu (%.2f/frame, with tick=%llu) "
        "markDirty=%llu transform=%llu offFlushThread=%llu uniqueDirty/flush=%.1f "
        "foreignWorld=%llu overflows=%llu lockContended=%llu poseLockContended=%llu; renderer first call after-flush=%llu "
        "before-flush=%llu during-flush=%llu; threads flush=%lu renderer=%lu; per flush "
        "engine=%.3fms plugin=%.3fms; tracks active=%llu created=%llu samples=%llu "
        "holds=%llu writes=%llu restores=%llu drops=%llu dead=%llu stale=%llu "
        "ineligible=%llu capMiss=%llu snaps[jump=%llu interval=%llu sameTime=%llu "
        "timeReset=%llu nonRigid=%llu]; assemblies markDirty=%llu transform=%llu "
        "partTransform=%llu partTracks=%llu linked candidates=%llu created=%llu; "
        "hands dirty=%llu created=%llu tracks=%llu writes=%llu; firstCommits=%llu; "
        "per-draw hook %s; "
        "writes %s.",
        seconds, frames, flushes,
        frames != 0 ? static_cast<double>(flushes) / static_cast<double>(frames) : 0.0,
        delta(current.plain.flushesWithTick, last.plain.flushesWithTick),
        delta(current.markDirtyCalls, last.markDirtyCalls),
        delta(current.markDirtyTransform, last.markDirtyTransform),
        delta(current.markDirtyOffFlushThread, last.markDirtyOffFlushThread),
        static_cast<double>(delta(current.plain.uniqueDirty, last.plain.uniqueDirty)) *
            perFlush,
        delta(current.plain.foreignWorldDirty, last.plain.foreignWorldDirty),
        delta(current.dirtyOverflows, last.dirtyOverflows),
        delta(current.dirtyLockContended, last.dirtyLockContended),
        delta(current.poseLockContended, last.poseLockContended),
        delta(current.rendererFirstAfterFlush, last.rendererFirstAfterFlush),
        delta(current.rendererFirstBeforeFlush, last.rendererFirstBeforeFlush),
        delta(current.rendererCallsDuringFlush, last.rendererCallsDuringFlush),
        static_cast<unsigned long>(g_sourceFlushThreadId.load(std::memory_order_relaxed)),
        static_cast<unsigned long>(g_sourceRendererThreadId.load(std::memory_order_relaxed)),
        static_cast<double>(delta(current.plain.flushEngineTicks,
                                  last.plain.flushEngineTicks)) /
            ticksPerMillisecond * perFlush,
        static_cast<double>(delta(current.plain.flushPluginTicks,
                                  last.plain.flushPluginTicks)) /
            ticksPerMillisecond * perFlush,
        static_cast<unsigned long long>(current.plain.activeTracks),
        delta(current.plain.tracksCreated, last.plain.tracksCreated),
        delta(current.plain.samples, last.plain.samples),
        delta(current.plain.holds, last.plain.holds),
        delta(current.plain.writes, last.plain.writes),
        delta(current.plain.restores, last.plain.restores),
        delta(current.plain.drops, last.plain.drops),
        delta(current.plain.deadTracks, last.plain.deadTracks),
        delta(current.plain.staleTracks, last.plain.staleTracks),
        delta(current.plain.ineligible, last.plain.ineligible),
        delta(current.plain.capacityMisses, last.plain.capacityMisses),
        delta(current.plain.jumpSnaps, last.plain.jumpSnaps),
        delta(current.plain.intervalSnaps, last.plain.intervalSnaps),
        delta(current.plain.sameTimeSnaps, last.plain.sameTimeSnaps),
        delta(current.plain.timeResets, last.plain.timeResets),
        delta(current.plain.nonRigid, last.plain.nonRigid),
        delta(current.assemblyMarkDirty, last.assemblyMarkDirty),
        delta(current.assemblyMarkDirtyTransform, last.assemblyMarkDirtyTransform),
        delta(current.partMarkDirtyTransform, last.partMarkDirtyTransform),
        static_cast<unsigned long long>(current.plain.activePartTracks),
        delta(current.plain.linkedCandidates, last.plain.linkedCandidates),
        delta(current.plain.linkedTracksCreated, last.plain.linkedTracksCreated),
        delta(current.plain.handsDirty, last.plain.handsDirty),
        delta(current.plain.handsTracksCreated, last.plain.handsTracksCreated),
        static_cast<unsigned long long>(current.plain.activeHandsTracks),
        delta(current.plain.handsWrites, last.plain.handsWrites),
        delta(current.plain.firstCommits, last.plain.firstCommits),
        g_renderModelGpuCopyHookSkipped ? "not installed" :
            (g_renderModelGpuCopyTrampoline != nullptr ? "installed" : "off"),
        SourceLevelWritesActive() ? "active" :
            (g_sourceLevelWrites ? "configured but inactive" : "disabled (Phase A)"));
    g_sourceLastLogSnapshot = current;
    g_sourceLastLogCounter = counter;
}

// Per handle: MarkDirty calls with any flags, plus those of the owner whose
// linked model (+0x1930) the flush commits along with it (0x2395A0). Every
// Commit (0x235680 -> 0x25ED30, which rebuilds a skinned model's visible
// meshes) follows a MarkDirty of the model or its owner, whatever the flags;
// the dirty list below keeps only transform dirties, so the skinned walk's
// skip rule reads this instead.
std::atomic<std::uint32_t> g_rwMarkDirtyCount[0x10000];

void CountMarkDirty(const unsigned char* model) {
    std::uint16_t handle = 0;
    memcpy(&handle, model + kRenderModelHandleOffset, sizeof(handle));
    g_rwMarkDirtyCount[handle].fetch_add(1, std::memory_order_relaxed);
    const unsigned char* linked = nullptr;
    memcpy(&linked, model + kRenderModelLinkedModelOffset, sizeof(linked));
    if (linked != nullptr && linked != model) {
        memcpy(&handle, linked + kRenderModelHandleOffset, sizeof(handle));
        g_rwMarkDirtyCount[handle].fetch_add(1, std::memory_order_relaxed);
    }
}

// Skinned vtbl+0xB8 = 0x25ED30, the only writer of a skinned model's visible
// meshes (+0x1C40/+0x1F40/+0x1E40) and surface list. Commit reaches it
// through vtbl+0xC8 (0x25D920), and so does asset init (vtbl+0x98, 0x25DBA0)
// without any MarkDirty, so it is counted at the writer itself.
constexpr std::size_t kSkinnedSurfaceRebuildSlot = 0xB8;
constexpr std::uintptr_t kSteamSkinnedSurfaceRebuildRva = 0x25ED30;
using SkinnedSurfaceRebuildFn = std::uint64_t(__fastcall*)(void*, std::uintptr_t,
                                                           std::uintptr_t, std::uintptr_t);
SkinnedSurfaceRebuildFn g_originalSkinnedSurfaceRebuild = nullptr;
bool g_skinnedSurfaceRebuildHooked = false;

extern "C" std::uint64_t __fastcall HookSkinnedSurfaceRebuild(
    void* model, std::uintptr_t a2, std::uintptr_t a3, std::uintptr_t a4) {
    const std::uint64_t result = g_originalSkinnedSurfaceRebuild(model, a2, a3, a4);
    std::uint16_t handle = 0;
    memcpy(&handle, static_cast<const unsigned char*>(model) + kRenderModelHandleOffset,
           sizeof(handle));
    g_rwMarkDirtyCount[handle].fetch_add(1, std::memory_order_release);
    return result;
}

extern "C" void __fastcall HookRenderModelMarkDirty(void* model, std::uintptr_t flags) {
    g_originalRenderModelMarkDirty(model, flags);
    g_sourceDiagnostics.markDirtyCalls.fetch_add(1, std::memory_order_relaxed);
    CountMarkDirty(static_cast<const unsigned char*>(model));
    if ((flags & kRenderModelDirtyTransform) == 0) {
        return;
    }
    g_sourceDiagnostics.markDirtyTransform.fetch_add(1, std::memory_order_relaxed);
    if (static_cast<const unsigned char*>(model)[kRenderModelAssemblyPartOffset] == 1) {
        g_sourceDiagnostics.partMarkDirtyTransform.fetch_add(1, std::memory_order_relaxed);
    }
    if (GetCurrentThreadId() != g_sourceFlushThreadId.load(std::memory_order_relaxed)) {
        g_sourceDiagnostics.markDirtyOffFlushThread.fetch_add(
            1, std::memory_order_relaxed);
    }
    void* world = nullptr;
    memcpy(&world, static_cast<unsigned char*>(model) + kRenderModelWorldOffset,
           sizeof(world));
    if (!TryAcquireSRWLockExclusive(&g_sourceDirtyLock)) {
        g_sourceDiagnostics.dirtyLockContended.fetch_add(1, std::memory_order_relaxed);
        AcquireSRWLockExclusive(&g_sourceDirtyLock);
    }
    if (g_sourceDirty.size() < kSourceDirtyCapacity) {
        std::uint16_t handle = 0;
        memcpy(&handle, static_cast<unsigned char*>(model) + kRenderModelHandleOffset,
               sizeof(handle));
        g_sourceDirty.push_back({model, world, 0, handle,
                                 g_sourceWorldGeneration.load(std::memory_order_acquire)});
    } else if (!g_sourceDirtyOverflowed) {
        g_sourceDirtyOverflowed = true;
        g_sourceDiagnostics.dirtyOverflows.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_sourceDirtyLock);
}

RenderModelMarkDirtyFn g_originalAssemblyMarkDirty = nullptr;

extern "C" void __fastcall HookAssemblyMarkDirty(void* model, std::uintptr_t flags) {
    // The original propagates to every part through the part's (hooked)
    // static MarkDirty slot, so parts reach the dirty list on their own.
    g_originalAssemblyMarkDirty(model, flags);
    g_sourceDiagnostics.assemblyMarkDirty.fetch_add(1, std::memory_order_relaxed);
    if ((flags & kRenderModelDirtyTransform) != 0) {
        g_sourceDiagnostics.assemblyMarkDirtyTransform.fetch_add(
            1, std::memory_order_relaxed);
    }
}


// Diagnostics/AutoContinueLoadScreen: when a level finishes loading with the
// "press a key to continue" prompt armed, the loading loop (0x4B190) waits for
// bit 1 of idCommonLocal+0x19A0, which the prompt's input callback (0x47D70)
// sets. This sets the same bit, once, half a second after the prompt is armed.
// Runs from the render-world flush hook, which keeps running on the main
// thread while the load screen is shown.
// Test-run loads for other mods (D2RW_LoadGame): queued from any thread,
// appended to the engine's command buffer from the flush hook on the main
// thread, which the main loop (0x45460) runs next iteration. The "LoadGame"
// command (handler 0x658D00) retries itself until a load can start. Only
// loads are offered, so a test harness cannot save.
constexpr std::uintptr_t kSteamCmdSystemPointerRva = 0x228BAE0;
constexpr std::uintptr_t kSteamCmdSystemVtableRva = 0x1AEF458;
constexpr std::uintptr_t kSteamCmdAppendTextRva = 0xFEC70;
constexpr std::size_t kCmdAppendTextSlot = 0x48;
SRWLOCK g_loadRequestLock = SRWLOCK_INIT;
std::vector<std::int32_t> g_loadRequests;
// [Diagnostics] TestLoadSlots=8,8,46 and TestLoadIntervalSeconds=45: a test
// run loads each slot in turn, one interval after the previous request (the
// first one interval after the first flush). Load only.
std::vector<std::int32_t> g_testLoadSlots;
std::size_t g_testLoadNext = 0;
double g_testLoadIntervalSeconds = 45.0;
LARGE_INTEGER g_testLoadLast{};
// [Diagnostics] TestCommands=cmd;cmd and TestCommandIntervalSeconds=10: console
// commands buffered one per interval (the first one interval after the first
// flush), for diagnostics that need the game to do something (a teleport).
std::vector<std::string> g_testCommands;
std::size_t g_testCommandNext = 0;
double g_testCommandIntervalSeconds = 10.0;
LARGE_INTEGER g_testCommandLast{};

void ReadTestLoadSettings() {
    wchar_t path[MAX_PATH]{};
    BuildSiblingPath(path, MAX_PATH, L"d2-high-fps-fix.ini");
    wchar_t list[256]{};
    GetPrivateProfileStringW(L"Diagnostics", L"TestLoadSlots", L"", list, 256, path);
    for (wchar_t* cursor = list; *cursor != L'\0';) {
        wchar_t* end = nullptr;
        const long slot = wcstol(cursor, &end, 10);
        if (end == cursor) {
            ++cursor;
            continue;
        }
        if (slot >= 0) {
            g_testLoadSlots.push_back(static_cast<std::int32_t>(slot));
        }
        cursor = end;
    }
    g_testLoadIntervalSeconds = std::max<UINT>(
        5, GetPrivateProfileIntW(L"Diagnostics", L"TestLoadIntervalSeconds", 45, path));
    if (!g_testLoadSlots.empty()) {
        Log("TestLoadSlots: %zu load(s), one every %.0f s.", g_testLoadSlots.size(),
            g_testLoadIntervalSeconds);
    }
    wchar_t commands[1024]{};
    GetPrivateProfileStringW(L"Diagnostics", L"TestCommands", L"", commands, 1024, path);
    std::string current;
    for (const wchar_t* cursor = commands;; ++cursor) {
        if (*cursor == L';' || *cursor == L'\0') {
            const std::size_t first = current.find_first_not_of(' ');
            if (first != std::string::npos) {
                g_testCommands.push_back(current.substr(first));
            }
            current.clear();
            if (*cursor == L'\0') {
                break;
            }
        } else if (*cursor >= 0x20 && *cursor < 0x7F) {
            current.push_back(static_cast<char>(*cursor));
        }
    }
    g_testCommandIntervalSeconds = std::max<UINT>(
        2, GetPrivateProfileIntW(L"Diagnostics", L"TestCommandIntervalSeconds", 10, path));
    if (!g_testCommands.empty()) {
        Log("TestCommands: %zu command(s), one every %.0f s.", g_testCommands.size(),
            g_testCommandIntervalSeconds);
    }
}

// The next test command when its interval has passed, else empty.
std::string DueTestCommand() {
    if (g_testCommandNext >= g_testCommands.size()) {
        return {};
    }
    // Many commands read gameLocal without a check: only while a player is in
    // play, and the interval restarts after every load.
    if (ReadPlayerEntity() == nullptr) {
        g_testCommandLast.QuadPart = 0;
        return {};
    }
    LARGE_INTEGER now{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    if (g_testCommandLast.QuadPart == 0) {
        g_testCommandLast = now;
        return {};
    }
    if (static_cast<double>(now.QuadPart - g_testCommandLast.QuadPart) /
            static_cast<double>(frequency.QuadPart) < g_testCommandIntervalSeconds) {
        return {};
    }
    g_testCommandLast = now;
    return g_testCommands[g_testCommandNext++];
}

void QueueDueTestLoad() {
    if (g_testLoadNext >= g_testLoadSlots.size()) {
        return;
    }
    LARGE_INTEGER now{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    if (g_testLoadLast.QuadPart == 0) {
        g_testLoadLast = now;
        return;
    }
    const double elapsed = static_cast<double>(now.QuadPart - g_testLoadLast.QuadPart) /
                           static_cast<double>(frequency.QuadPart);
    if (elapsed < g_testLoadIntervalSeconds) {
        return;
    }
    g_testLoadLast = now;
    const std::int32_t slot = g_testLoadSlots[g_testLoadNext++];
    Log("TestLoadSlots: requesting slot %d (%zu of %zu).", slot, g_testLoadNext,
        g_testLoadSlots.size());
    AcquireSRWLockExclusive(&g_loadRequestLock);
    g_loadRequests.push_back(slot);
    ReleaseSRWLockExclusive(&g_loadRequestLock);
}

void AppendQueuedLoadCommands() {
    if (g_layout != &kSteamLayout) {
        return;
    }
    QueueDueTestLoad();
    std::vector<std::int32_t> requests;
    AcquireSRWLockExclusive(&g_loadRequestLock);
    requests.swap(g_loadRequests);
    ReleaseSRWLockExclusive(&g_loadRequestLock);
    const std::string command = DueTestCommand();
    if (requests.empty() && command.empty()) {
        return;
    }
    void* cmdSystem = nullptr;
    memcpy(&cmdSystem, reinterpret_cast<const void*>(g_executableBase + kSteamCmdSystemPointerRva),
           sizeof(cmdSystem));
    void** vtable = cmdSystem != nullptr ? *static_cast<void***>(cmdSystem) : nullptr;
    if (vtable == nullptr ||
        reinterpret_cast<std::uintptr_t>(vtable) != g_executableBase + kSteamCmdSystemVtableRva ||
        reinterpret_cast<std::uintptr_t>(vtable[kCmdAppendTextSlot / sizeof(void*)]) !=
            g_executableBase + kSteamCmdAppendTextRva) {
        Log("D2RW_LoadGame: the command system did not match this build; %zu request(s) dropped.",
            requests.size() + (command.empty() ? 0 : 1));
        return;
    }
    using AppendTextFn = void(__fastcall*)(void*, const char*);
    const auto append = reinterpret_cast<AppendTextFn>(vtable[kCmdAppendTextSlot / sizeof(void*)]);
    for (std::int32_t slot : requests) {
        char text[32];
        snprintf(text, sizeof(text), "LoadGame %d\n", slot);
        append(cmdSystem, text);
        Log("D2RW_LoadGame: buffered \"LoadGame %d\" (thread %lu).", slot, GetCurrentThreadId());
    }
    if (!command.empty()) {
        const std::string line = command + "\n";
        append(cmdSystem, line.c_str());
        Log("TestCommands: buffered \"%s\" (%zu of %zu).", command.c_str(), g_testCommandNext,
            g_testCommands.size());
    }
}

void TryAutoContinueLoadScreen() {
    if (!g_autoContinueLoadScreen) {
        return;
    }
    static std::uint64_t armedCounter = 0;
    static bool continued = false;
    auto* common = reinterpret_cast<unsigned char*>(
        g_executableBase + g_layout->commonObjectRva);
    std::uintptr_t vtable = 0;
    memcpy(&vtable, common, sizeof(vtable));
    if (vtable != g_executableBase + g_layout->commonVtableRva) {
        return;
    }
    std::int32_t promptHandle = 0;
    memcpy(&promptHandle, common + g_layout->commonLoadPromptHandleOffset,
           sizeof(promptHandle));
    if (promptHandle == -1) {
        armedCounter = 0;
        continued = false;
        return;
    }
    const std::uint64_t now = ReadPerformanceCounter();
    if (armedCounter == 0) {
        armedCounter = now;
        return;
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    if (continued || now - armedCounter <
                         static_cast<std::uint64_t>(frequency.QuadPart / 2)) {
        return;
    }
    continued = true;
    InterlockedOr8(reinterpret_cast<volatile char*>(
                       common + g_layout->commonLoadFlagsOffset), 2);
    Log("AutoContinueLoadScreen: the load-screen prompt was armed; continued "
        "without a key press.");
}

void ForgetPauseMenu();

// A world flushed that is not known: a level change. The tracks of worlds the
// engine freed are forgotten without touching their models; a world that is still alive keeps its tracks (its live list checks
// them every flush, and forgetting them would leave the matrices they wrote).
void HandleSourceWorldChange(void* world) {
    std::uint64_t dropped = 0;
    for (std::uint32_t index : g_sourceActive) {
        SourceTrack& track = g_sourceTracks[index];
        if (track.model != nullptr && track.world != world &&
            !SourceWorldKnown(track.world)) {
            track = {};
            ++dropped;
            ++g_sourceCounters.deadTracks;
        }
    }
    CompactSourceTrackList();
    ClearScreenParticleState("render world change");
    ForgetPauseMenu();
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 64) {
        Log("Render world change: generation %llu, forgot %llu tracks of freed worlds.", static_cast<unsigned long long>(g_sourceWorldGeneration.load()),
            static_cast<unsigned long long>(dropped));
    }
}

// ---------------------------------------------------------------------------
// Render-world export (D2RW_GetSnapshot), for other mods such as Luma's RT
// scene. Built at the end of each flush of the game's own render world, after
// the source-level writes, so each model's +0x20 is the matrix drawn this
// frame. Nothing is built until the first D2RW_GetSnapshot call.
//
// Contract: read on the game thread between the end of one flush and the start
// of the next. sequence is odd while the snapshot is being written.
// models is indexed by render-world handle for [0, handleCount); entries
// removed this frame follow at [handleCount, modelCount). Entries without the
// alive or removed flag are empty slots.
// ---------------------------------------------------------------------------

// 2: modelClass (was pad) and the classes past static and skinned.
// 3: per-model render geometry (surfaces, streams, vertex declarations) and
//    skinning (joint buffers, LOD, visible meshes); D2RWModel grew to 208 bytes.
constexpr std::uint32_t kRenderWorldExportVersion = 3;

// D2RWModel::modelClass. All of these keep their world matrix at +0x20 and
// share Commit, so world[] means the same thing for each (Steam vtables, see
// render-world-coverage.md). Particles (world-space geometry), fog zones and
// volumetrics are left out.
// D2RWModel::visibility, from the model's byte at +0x1C30 (bit 4
// m_mayBeDrawn, bit 5 m_mayCastShadows; the engine's own getters 0x990450 and
// 0x990460). A shadow-only proxy casts shadows but is never drawn.
constexpr std::size_t kRenderModelVisibilityOffset = 0x1C30;
enum : std::uint8_t {
    kRwMayBeDrawn = 0x01,
    kRwMayCastShadows = 0x02,
};
std::uint8_t ReadRenderModelVisibility(const unsigned char* bytes) {
    const std::uint8_t raw = bytes[kRenderModelVisibilityOffset];
    return static_cast<std::uint8_t>(((raw & 0x10) != 0 ? kRwMayBeDrawn : 0) |
                                     ((raw & 0x20) != 0 ? kRwMayCastShadows : 0));
}

enum : std::uint8_t {
    kRwClassStatic = 0,
    kRwClassSkinned = 1,
    kRwClassImposter = 2,
    kRwClassSwarm = 3,     // rats, bloodflies
    kRwClassAssembly = 4,  // the assembly itself; its parts are static models
    kRwClassBase = 5,      // idRenderModel used directly
    kRwClassGui = 6,
};
struct RwExtraClass {
    std::uintptr_t vtableRva;
    std::uint8_t modelClass;
};
constexpr RwExtraClass kSteamRwExtraClasses[] = {
    {0x1B083C8, kRwClassImposter}, {0x1C44AB8, kRwClassSwarm},
    {0x1B03BC8, kRwClassAssembly}, {0x1B08128, kRwClassBase},
    {0x1B078C8, kRwClassGui},
};
// Render-world handles are u16.
constexpr std::uint32_t kRenderWorldExportMaxHandles = 0x10000;

enum : std::uint8_t {
    kRwAlive = 0x01,
    kRwRemoved = 0x02,
    kRwMoved = 0x04,
    kRwDrawn = 0x08,  // Not known yet; always 0.
    kRwFirstPerson = 0x10,
    kRwSkinned = 0x20,
    kRwAssemblyPart = 0x40,
    kRwGeometryChanged = 0x80,  // surfaces re-read this frame (new slice)
};

struct D2RWModel {
    void* model;
    std::uint16_t handle;
    std::uint8_t lod;
    std::uint8_t flags;
    std::uint8_t modelClass;  // kRwClass*; version 1 called this padding
    std::uint8_t visibility;  // kRwMayBeDrawn | kRwMayCastShadows (model +0x1C30)
    std::uint8_t reserved[2];
    std::uint64_t assetId;
    float world[16];
    float prevWorld[16];
    // Version 3. Geometry: surfaces [firstSurface, +surfaceCount) of the
    // snapshot's surfaces[]. Skinned models only from jointBuffer on.
    std::uint32_t firstSurface;
    std::uint32_t surfaceCount;
    void* jointBuffer[2];  // ID3D11Buffer*, idJointMat (3x4 float, 48 B) each
    const void* jointCpu;  // CPU copy of the current joints (idJointMat array)
    std::uint32_t jointCount;
    std::uint8_t currentJointBuffer;   // index into jointBuffer, this frame
    std::uint8_t previousJointBuffer;  // last frame's
    std::uint8_t reserved2[2];
    std::int32_t lodIndex;          // m_currentLodIndex
    std::int32_t visibleMeshCount;  // m_numVisibleMeshes
    const std::int32_t* visibleMeshIndices;  // m_originalMeshIndex[64]
};
static_assert(sizeof(D2RWModel) == 208, "D2RWModel layout");

// One surface of a render model, as the game draws it (0x2BB720): bind
// indexBuffer at offset 0 with indexFormat, DrawIndexed(indexCount,
// startIndex, 0); vertex streams [firstStream, +streamCount) of the
// snapshot's streams[] go to IA slots 0..n-1. indexBuffer null: not indexed.
struct D2RWSurface {
    const void* material;     // idMaterial*, the same key as D2RWStaticDraw.material
    const char* materialName;
    void* indexBuffer;        // ID3D11Buffer*
    std::uint32_t indexFormat;  // DXGI 57 R16_UINT / 42 R32_UINT
    std::uint32_t startIndex;
    std::uint32_t indexCount;
    std::uint32_t vertexCount;
    std::uint32_t topology;   // D3D11_PRIMITIVE_TOPOLOGY
    std::uint32_t declId;     // into the snapshot's vertex declarations, 0xFFFFFFFF unknown
    std::uint32_t firstStream;
    std::uint32_t streamCount;
    // Skinned: the surface's first joint (mtxOffset); decls with SKININDICES
    // (3, 4, 9, 10, 7) blend per vertex from here (material +0x4A bit 0/1 =
    // useSkinning/useSkinning8, bits 16/17 of materialFlags). kD2RWJointNone =
    // cloth (decl 11), already posed in model space: use the vertices as is.
    std::uint32_t jointOffset;
    std::uint32_t materialFlags;  // material bytes +0x48..+0x4B; bit 28 (+0x4B bit 4) = alpha test, ref 0.5
};
static_assert(sizeof(D2RWSurface) == 64, "D2RWSurface layout");
constexpr std::uint32_t kD2RWJointNone = 0xFFFFFFFFu;

struct D2RWStream {
    void* buffer;  // ID3D11Buffer*
    std::uint32_t byteOffset;
    std::uint32_t stride;
};

// The engine's 13 vertex declaration element lists (0x2D0DC0) in construction
// order; kD2VertexDecls maps engine ids (u16 at decl+0x12) to them.
struct D2RWVertexElement {
    const char* semantic;  // "VERTEX_POSITION", "VERTEX_SKININDICES", ...
    std::uint8_t semanticIndex;
    std::uint8_t byteOffset;
    std::uint8_t inputSlot;
    std::uint8_t reserved;
    std::uint32_t dxgiFormat;
};
struct D2RWVertexDecl {
    std::uint32_t elementCount;
    std::uint32_t reserved;
    const D2RWVertexElement* elements;
};

#define D2RW_E(sem, idx, fmt, off, slot) {sem, idx, off, slot, 0, fmt}
constexpr D2RWVertexElement kD2Decl0[] = {D2RW_E("VERTEX_POSITION", 0, 16, 0, 0)};
constexpr D2RWVertexElement kD2Decl1[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 34, 12, 0),
    D2RW_E("VERTEX_TEXCOORD", 1, 34, 16, 0), D2RW_E("VERTEX_NORMAL", 0, 31, 20, 0),
    D2RW_E("VERTEX_TANGENT", 0, 31, 24, 0), D2RW_E("VERTEX_COLOR", 0, 28, 28, 0)};
constexpr D2RWVertexElement kD2Decl2[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 34, 0, 1),
    D2RW_E("VERTEX_TEXCOORD", 1, 34, 4, 1), D2RW_E("VERTEX_NORMAL", 0, 31, 8, 1),
    D2RW_E("VERTEX_TANGENT", 0, 31, 12, 1), D2RW_E("VERTEX_COLOR", 0, 28, 16, 1)};
constexpr D2RWVertexElement kD2Decl3[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 34, 12, 0),
    D2RW_E("VERTEX_TEXCOORD", 1, 34, 16, 0), D2RW_E("VERTEX_NORMAL", 0, 31, 20, 0),
    D2RW_E("VERTEX_TANGENT", 0, 31, 24, 0), D2RW_E("VERTEX_COLOR", 0, 28, 28, 0),
    D2RW_E("VERTEX_TEXCOORD", 3, 28, 32, 0)};
constexpr D2RWVertexElement kD2Decl4[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 34, 12, 0),
    D2RW_E("VERTEX_TEXCOORD", 1, 34, 12, 0), D2RW_E("VERTEX_TEXCOORD", 4, 10, 12, 0),
    D2RW_E("VERTEX_NORMAL", 0, 31, 20, 0), D2RW_E("VERTEX_TANGENT", 0, 31, 24, 0),
    D2RW_E("VERTEX_COLOR", 0, 28, 28, 0), D2RW_E("VERTEX_TEXCOORD", 5, 10, 32, 0)};
constexpr D2RWVertexElement kD2Decl5[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 34, 12, 0),
    D2RW_E("VERTEX_TEXCOORD", 1, 34, 16, 0), D2RW_E("VERTEX_NORMAL", 0, 31, 20, 0),
    D2RW_E("VERTEX_TANGENT", 0, 31, 24, 0), D2RW_E("VERTEX_SKINWEIGHTS", 0, 28, 28, 0),
    D2RW_E("VERTEX_SKININDICES", 0, 30, 32, 0)};
constexpr D2RWVertexElement kD2Decl6[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 34, 0, 1),
    D2RW_E("VERTEX_TEXCOORD", 1, 34, 4, 1), D2RW_E("VERTEX_NORMAL", 0, 31, 0, 2),
    D2RW_E("VERTEX_TANGENT", 0, 31, 0, 3), D2RW_E("VERTEX_SKINWEIGHTS", 0, 28, 0, 4),
    D2RW_E("VERTEX_SKININDICES", 0, 30, 4, 4)};
constexpr D2RWVertexElement kD2Decl7[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 34, 12, 0),
    D2RW_E("VERTEX_TEXCOORD", 1, 34, 16, 0), D2RW_E("VERTEX_NORMAL", 0, 31, 20, 0),
    D2RW_E("VERTEX_TANGENT", 0, 31, 24, 0), D2RW_E("VERTEX_SKINWEIGHTS", 0, 28, 28, 0),
    D2RW_E("VERTEX_SKINWEIGHTS", 1, 28, 32, 0), D2RW_E("VERTEX_SKININDICES", 0, 30, 36, 0),
    D2RW_E("VERTEX_SKININDICES", 1, 30, 40, 0)};
constexpr D2RWVertexElement kD2Decl8[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 34, 0, 1),
    D2RW_E("VERTEX_TEXCOORD", 1, 34, 4, 1), D2RW_E("VERTEX_NORMAL", 0, 31, 0, 2),
    D2RW_E("VERTEX_TANGENT", 0, 31, 0, 3), D2RW_E("VERTEX_SKINWEIGHTS", 0, 28, 0, 4),
    D2RW_E("VERTEX_SKINWEIGHTS", 1, 28, 4, 4), D2RW_E("VERTEX_SKININDICES", 0, 30, 8, 4),
    D2RW_E("VERTEX_SKININDICES", 1, 30, 12, 4)};
constexpr D2RWVertexElement kD2Decl9[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_POSITION", 1, 6, 0, 1),
    D2RW_E("VERTEX_TEXCOORD", 0, 34, 0, 2), D2RW_E("VERTEX_TEXCOORD", 1, 34, 4, 2),
    D2RW_E("VERTEX_NORMAL", 0, 31, 0, 3), D2RW_E("VERTEX_TANGENT", 0, 31, 0, 4)};
constexpr D2RWVertexElement kD2Decl10[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_NORMAL", 0, 6, 12, 0)};
constexpr D2RWVertexElement kD2Decl11[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 16, 12, 0),
    D2RW_E("VERTEX_NORMAL", 0, 31, 20, 0), D2RW_E("VERTEX_COLOR", 0, 28, 24, 0)};
constexpr D2RWVertexElement kD2Decl12[] = {
    D2RW_E("VERTEX_POSITION", 0, 6, 0, 0), D2RW_E("VERTEX_TEXCOORD", 0, 34, 12, 0),
    D2RW_E("VERTEX_TEXCOORD", 1, 34, 16, 0), D2RW_E("VERTEX_COLOR", 0, 31, 20, 0),
    D2RW_E("VERTEX_NORMAL", 0, 31, 24, 0), D2RW_E("VERTEX_TANGENT", 0, 31, 28, 0),
    D2RW_E("VERTEX_SKINWEIGHTS", 0, 28, 32, 0), D2RW_E("VERTEX_SKININDICES", 0, 30, 36, 0),
    D2RW_E("VERTEX_SKINWEIGHTS", 1, 28, 40, 0), D2RW_E("VERTEX_SKININDICES", 1, 30, 44, 0),
    D2RW_E("VERTEX_TEXCOORD", 4, 10, 48, 0), D2RW_E("VERTEX_TEXCOORD", 5, 10, 56, 0)};
#undef D2RW_E
#define D2RW_D(table) {static_cast<std::uint32_t>(std::size(table)), 0, table}
// Indexed by engine id. kD2DeclN above are the engine's element lists in
// construction order (manager+0x138+0x10*k); 0x2D0DC0 gives decl i the list
// k = [0, 1, 4, 5, 7, 10, 11, 12, 2, 6, 8, 9, 3][i] through jump tables.
// 3/4/9/10 skinned (4/8 bones, single/split), 8 static world split, 11 cloth
// (POSITION1 = previous position).
constexpr D2RWVertexDecl kD2VertexDecls[] = {
    D2RW_D(kD2Decl0), D2RW_D(kD2Decl1), D2RW_D(kD2Decl4), D2RW_D(kD2Decl5), D2RW_D(kD2Decl7),
    D2RW_D(kD2Decl10), D2RW_D(kD2Decl11), D2RW_D(kD2Decl12), D2RW_D(kD2Decl2), D2RW_D(kD2Decl6),
    D2RW_D(kD2Decl8), D2RW_D(kD2Decl9), D2RW_D(kD2Decl3)};
#undef D2RW_D

struct D2RWSnapshot {
    std::uint32_t version;
    std::uint32_t frameIndex;
    std::uint32_t worldGeneration;
    std::uint32_t flags;  // bit0: level changed this frame
    std::uint32_t modelCount;
    std::uint32_t addedCount;
    std::uint32_t removedCount;
    std::uint32_t movedCount;
    const D2RWModel* models;
    const std::uint32_t* added;
    const std::uint32_t* removed;
    const std::uint32_t* moved;
    std::uint32_t handleCount;
    volatile std::uint32_t sequence;
    void* world;
    // Version 3.
    const D2RWSurface* surfaces;
    const D2RWStream* streams;
    const D2RWVertexDecl* vertexDecls;  // indexed by D2RWSurface::declId
    std::uint32_t surfaceCount;
    std::uint32_t streamCount;
    std::uint32_t vertexDeclCount;
    // Bit 0: modelTimes/viewParms present, bit 1: modelDraw present (served
    // for GetSnapshot(3) and (4); version stays 3 so version-3 readers keep
    // working; check each bit before reading the field).
    std::uint32_t extensions;
    // Extension 1 (wind/time inputs).
    const struct D2RWModelTime* modelTimes;  // parallel to models
    const struct D2RWViewParms* viewParms;   // seqlocked, see D2RW_GetViewParms
    // Extension 2 (bit 1): per model, the inputs 0x340410 uses to build MV/MVP.
    const struct D2RWModelDraw* modelDraw;   // parallel to models
    // Extension 3 (bit 2): per skinned model, the joint palette the pose
    // upload (0x25F930) would send this frame, drawn or not.
    const struct D2RWSkinPalette* skinPalettes;  // parallel to models
};
// rows: paddedJointCount idJointMat (12 floats each: the 3x4 matrix
// row-major, translation at [3], [7], [11]), as at +0x1FF8. Produced at the
// flush for every alive skinned model with the same PrepareSkeletalPose
// evaluation and presentation context the upload hook uses; jointCpu when
// interpolation does not apply. Valid until the next build.
struct D2RWSkinPalette {
    const float* rows;           // null: no palette (not skinned, or rejected)
    std::uint32_t jointCount;    // +0x1FE0
    std::uint32_t paddedJointCount;  // (jointCount + 7) & ~7
    std::uint32_t frameIndex;    // D2RWSnapshot::frameIndex
    std::uint8_t source;         // 1 interpolated, 2 jointCpu
    std::uint8_t reserved[3];
};
static_assert(sizeof(D2RWSkinPalette) == 24, "D2RWSkinPalette layout");
// Per model, read when it is added or moves (render-model fields; 0x340410):
// mv = V(view+0x7450) x world, mvp = P(view+0x7390) x mv, float SSE, row-major
// rows ((a.y*B1 + a.x*B0) + a.z*B2) + a.w*B3 (0x10AD80), unless drawFlags
// selects another path: 0x40 identity, 0x80 screen/GUI, 0x20 camera-relative
// (translation = view camPos - origin). drawFlags2 bit 0 = billboard
// (0x340970). projScale != 1 with view noProjRebuild == 0: P is rebuilt per
// model from the view FOV x projScale (0x1098E0).
struct D2RWModelDraw {
    std::uint8_t drawFlags;    // model +0x18BC
    std::uint8_t drawFlags2;   // model +0x18BD
    std::uint8_t reserved[2];
    float projScale;           // model +0x18B4
    float origin[3];           // model +0x1860
};
static_assert(sizeof(D2RWModelDraw) == 20, "D2RWModelDraw layout");
// Per model: the time its shaders see (localTime x = absTime[timeScale] +
// timeOffset, y = deltaTime[timeScale]; 0x319560).
struct D2RWModelTime {
    float timeOffset;          // model +0x1C2C (m_timeOffset)
    std::uint8_t timeScale;    // (model +0x1C31 >> 4) & 7, index into absTime/deltaTime
    std::uint8_t reserved[3];
};
static_assert(sizeof(D2RWModelTime) == 8, "D2RWModelTime layout");
// The main view's parameters (0x3586A0 from 0x351780, once per frame on the
// main thread, after that frame's render-world flush). Read with the seqlock:
// sequence odd = being written; copy, then check sequence is unchanged.
struct D2RWViewParms {
    std::uint32_t version;         // 1
    volatile std::uint32_t sequence;
    std::uint64_t flushSerial;     // render-world flushes seen before this view setup
    double absTime[5];             // renderView_t +0x8
    float deltaTime[5];            // renderView_t +0x30
    std::uint32_t staticTimeScale; // 3 when viewDef +0x39D4 is set, else 1 (static world localTime)
    std::int32_t viewId;           // renderView_t +0x44
    std::uint32_t envCount;        // environment parameters below
    float globalWind[4];           // exe+0x31AF678 (static wind records; never written, zero)
    std::uint16_t envIndex[640];   // global parameter index (decl = D2RW_ParmName)
    float envValue[640][4];
    // Version 2: the main view's matrices (viewDef offsets, row-major floats
    // as 0x10AD80 multiplies them) and the per-model projection inputs.
    float viewMatrix[16];          // viewDef +0x7450 (V)
    float projectionMatrix[16];    // viewDef +0x7390 (P)
    float viewProjection[16];      // viewDef +0x7510 (the cb's VP)
    float prevViewProjection[16];  // viewDef +0x7590
    float cameraPosition[3];       // viewDef +0x3A78
    float fov[2];                  // viewDef +0x3A6C, +0x3A70
    std::uint8_t noProjRebuild;    // viewDef +0x3A66 (nonzero: no per-model P)
    std::uint8_t reserved[3];
};

// ---------------------------------------------------------------------------
// Per-view parameter setup (0x3586A0, paramCtx rcx, viewDef rdx): sets Time,
// worldTime, localTime and the view's environment parameters. Its renderView_t
// sits at viewDef+0x39D0: absTime double[5] +0x8, deltaTime float[5] +0x30,
// viewID +0x44, m_viewIdStudio +0x48, m_environmentParms +0xBC0 (an
// idStaticParmBlock<640>: values* +0, u16 indices* +0x10, count +0x18). The
// static world's localTime uses timescale 3 when viewDef byte +0x39D4 is set,
// else 1. Called once per rendered view; this first pass records which views
// run, on which thread and when relative to the flush (RenderWorldExportLog).
// ---------------------------------------------------------------------------
constexpr std::uintptr_t kSteamViewParmSetupRva = 0x3586A0;
constexpr unsigned char kSteamViewParmSetupBytes[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57};
using ViewParmSetupFn = std::uint64_t(__fastcall*)(void*, void*, void*, void*);
ViewParmSetupFn g_originalViewParmSetup = nullptr;

D2RWViewParms g_viewParms{2};
std::uint64_t g_viewFlushSerial = 0;  // main thread: render-world flushes so far
std::atomic<const void*> g_mainViewDef{nullptr};          // last main view's viewDef
// The last few main viewDefs with the flush serial they were set up after;
// the renderer runs a frame behind the main thread, so a gather write is
// matched to its own view here, not to whatever view is newest.
struct MainViewRecord {
    std::atomic<const void*> viewDef{nullptr};
    std::atomic<std::uint32_t> serial{0};
};
MainViewRecord g_mainViews[4];
std::atomic<std::uint32_t> g_mainViewNext{0};
std::atomic<std::uint32_t> g_drawSerial{0};               // g_viewFlushSerial, for job threads
std::uint64_t g_viewSetups = 0;
std::uint64_t g_viewSetupsPerFlushMax = 0;
std::uint64_t g_viewSetupsSinceFlush = 0;
constexpr std::uintptr_t kSteamMainViewSetupReturnRva = 0x351E87;  // in 0x351780

// Only the main view's setup (called from 0x351780 on the main thread) is
// copied; the backend calls it again ~65 times a frame from job threads
// (0x2C5E60), which are passed straight through.
extern "C" std::uint64_t __fastcall HookViewParmSetup(void* context, void* viewDef, void* c, void* d) {
    if (reinterpret_cast<std::uintptr_t>(_ReturnAddress()) ==
            g_executableBase + kSteamMainViewSetupReturnRva &&
        viewDef != nullptr) {
        D2_ZONE_BEGIN(zView, "view parms copy");
        const auto* bytes = static_cast<const unsigned char*>(viewDef);
        const unsigned char* view = bytes + 0x39D0;
        D2RWViewParms& out = g_viewParms;
        out.sequence = out.sequence + 1;  // odd: writing
        MemoryBarrier();
        out.flushSerial = g_viewFlushSerial;
        memcpy(out.absTime, view + 0x8, sizeof(out.absTime));
        memcpy(out.deltaTime, view + 0x30, sizeof(out.deltaTime));
        out.staticTimeScale = bytes[0x39D4] != 0 ? 3u : 1u;
        out.viewId = ReadAt<std::int32_t>(view, 0x44);
        memcpy(out.globalWind, reinterpret_cast<const void*>(g_executableBase + 0x31AF678),
               sizeof(out.globalWind));
        const unsigned char* env = view + 0xBC0;
        const auto* values = ReadAt<const unsigned char*>(env, 0x0);
        const auto* indices = ReadAt<const std::uint16_t*>(env, 0x10);
        std::uint32_t count = ReadAt<std::uint32_t>(env, 0x18) & 0xFFFFFF;
        if (values == nullptr || indices == nullptr) {
            count = 0;
        }
        count = std::min<std::uint32_t>(count, 640);
        memcpy(out.envIndex, indices, count * sizeof(std::uint16_t));
        memcpy(out.envValue, values, count * 16u);
        out.envCount = count;
        memcpy(out.viewMatrix, bytes + 0x7450, sizeof(out.viewMatrix));
        memcpy(out.projectionMatrix, bytes + 0x7390, sizeof(out.projectionMatrix));
        memcpy(out.viewProjection, bytes + 0x7510, sizeof(out.viewProjection));
        memcpy(out.prevViewProjection, bytes + 0x7590, sizeof(out.prevViewProjection));
        memcpy(out.cameraPosition, bytes + 0x3A78, sizeof(out.cameraPosition));
        memcpy(out.fov, bytes + 0x3A6C, sizeof(out.fov));
        out.noProjRebuild = bytes[0x3A66];
        g_mainViewDef.store(viewDef, std::memory_order_release);
        {
            MainViewRecord& record =
                g_mainViews[g_mainViewNext.fetch_add(1, std::memory_order_relaxed) & 3];
            record.viewDef.store(nullptr, std::memory_order_relaxed);
            record.serial.store(static_cast<std::uint32_t>(g_viewFlushSerial),
                                std::memory_order_relaxed);
            record.viewDef.store(viewDef, std::memory_order_release);
        }
        MemoryBarrier();
        out.sequence = out.sequence + 1;  // even: stable
        ++g_viewSetups;
        ++g_viewSetupsSinceFlush;
        D2_ZONE_END(zView);
    }
    return g_originalViewParmSetup(context, viewDef, c, d);
}

// Main thread, at each render-world flush.
void NoteViewFlush() {
    ++g_viewFlushSerial;
    g_drawSerial.store(static_cast<std::uint32_t>(g_viewFlushSerial), std::memory_order_release);
    g_viewSetupsPerFlushMax = std::max(g_viewSetupsPerFlushMax, g_viewSetupsSinceFlush);
    g_viewSetupsSinceFlush = 0;
}

bool InstallViewParmSetupHook() {
    if (g_layout != &kSteamLayout) {
        return false;
    }
    auto* entry = reinterpret_cast<unsigned char*>(g_executableBase + kSteamViewParmSetupRva);
    if (memcmp(entry, kSteamViewParmSetupBytes, sizeof(kSteamViewParmSetupBytes)) != 0) {
        Log("View parameter hook not installed: 0x3586A0 does not match this build.");
        return false;
    }
    auto* trampoline = AllocateHookTrampoline();
    if (trampoline == nullptr) {
        return false;
    }
    // The 14 replayed bytes have no RIP-relative operand; mov rax,rsp runs at
    // the trampoline's entry with the caller's rsp, as at the original.
    memcpy(trampoline, entry, sizeof(kSteamViewParmSetupBytes));
    WriteAbsoluteIndirectJump(trampoline + sizeof(kSteamViewParmSetupBytes),
                              entry + sizeof(kSteamViewParmSetupBytes));
    FlushInstructionCache(GetCurrentProcess(), trampoline, 0x40);
    unsigned char patch[14];
    WriteAbsoluteIndirectJump(patch, reinterpret_cast<const void*>(&HookViewParmSetup));
    DWORD oldProtection = 0;
    if (!VirtualProtect(entry, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtection)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    g_originalViewParmSetup = reinterpret_cast<ViewParmSetupFn>(trampoline);
    RegisterTrampolineUnwind(trampoline, entry, "view parameter");
    memcpy(entry, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(patch), oldProtection, &ignored);
    Log("Installed the view parameter hook at RVA 0x3586A0.");
    return true;
}

// ---------------------------------------------------------------------------
// Which view last wrote a model's +0x120 (MV) / +0x1A0 (MVP). 0x340410
// (rcx MV out, rdx MVP out, r8 model, r9 view, three float stack args, void)
// builds them; its only call that stores into the model is the dynamic-model
// gather's at 0x31B7CB (returns to 0x31B7D0, followed by straight-line code
// that rotates the previous matrices and stores both). The other caller,
// 0x319BB0 (returns to 0x319C33), keeps them local. So a call returning to
// 0x31B7D0 is exactly one write of that model's matrices for that view.
// (re-corpus notes/dyn-model-gather.md)
// ---------------------------------------------------------------------------
constexpr std::uintptr_t kSteamModelMatricesRva = 0x340410;
constexpr std::uintptr_t kSteamGatherMatricesReturnRva = 0x31B7D0;
// 0x319BB0 (from 0x351630) builds a model's MV/MVP into locals and hands the
// MVP to the draw parameters (0x31A0A0, or rows into ctx+0x123F8.. via
// 0x10B310); the model's +0x120/+0x1A0 are not touched.
constexpr std::uintptr_t kSteamDrawMatricesReturnRva = 0x319C33;
constexpr unsigned char kSteamModelMatricesBytes[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x55, 0x57, 0x41, 0x56};
using ModelMatricesFn = void(__fastcall*)(void*, void*, void*, void*, float, float, float);
ModelMatricesFn g_originalModelMatrices = nullptr;

struct DrawnStamp {
    std::atomic<const void*> model{nullptr};
    std::atomic<const void*> view{nullptr};
    std::atomic<std::uint32_t> serial{0};
    std::atomic<std::uint32_t> writes{0};  // views that wrote it in that serial
    std::atomic<std::uint32_t> viewSerial{0};  // flush serial of the main view written for
    std::atomic<std::uint32_t> mainView{0};    // 1: written for a main view (at write time)
};

// Write time: the flush serial of a main view, or false when the view is not
// one of the recent main views.
bool MainViewSerial(const void* view, std::uint32_t& serial) {
    for (MainViewRecord& record : g_mainViews) {
        if (record.viewDef.load(std::memory_order_acquire) == view) {
            serial = record.serial.load(std::memory_order_relaxed);
            return record.viewDef.load(std::memory_order_acquire) == view;
        }
    }
    return false;
}
std::unique_ptr<DrawnStamp[]> g_drawnStamps;  // per handle, kRenderWorldExportMaxHandles
std::atomic<std::uint64_t> g_drawnStamped{0};
std::atomic<std::uint64_t> g_drawnStampedMain{0};
std::atomic<std::uint64_t> g_drawnRewritten{0};  // second view in the same serial

// The matrices 0x319BB0 built for a model's draw, per handle; last writer
// wins, guarded by a tiny spin lock since draws run on job threads.
struct DrawMatrices {
    std::atomic<std::uint32_t> lock{0};
    const void* model = nullptr;
    const void* view = nullptr;
    std::uint32_t serial = 0;
    std::uint32_t writes = 0;  // calls for this model in that serial
    float mv[16];
    float mvp[16];
    float args[3];  // 0x340410's float stack arguments 5..7 (projection inputs)
};
std::unique_ptr<DrawMatrices[]> g_drawMatrices;  // per handle
std::atomic<std::uint64_t> g_drawCalls{0};
std::atomic<std::uint64_t> g_drawCallsMain{0};
std::atomic<std::uint64_t> g_drawCallsRepeat{0};  // same model again in the same serial
std::atomic<std::uint64_t> g_drawCallsOtherSite{0};
std::atomic<const void*> g_drawLastOtherView{nullptr};

void LockDrawMatrices(DrawMatrices& entry) {
    while (entry.lock.exchange(1, std::memory_order_acquire) != 0) {
        YieldProcessor();
    }
}

extern "C" void __fastcall HookModelMatrices(void* mv, void* mvp, void* model, void* view,
                                             float a5, float a6, float a7) {
    if (reinterpret_cast<std::uintptr_t>(_ReturnAddress()) ==
            g_executableBase + kSteamGatherMatricesReturnRva &&
        model != nullptr) {
        std::uint16_t handle = 0;
        memcpy(&handle, static_cast<const unsigned char*>(model) + kRenderModelHandleOffset,
               sizeof(handle));
        DrawnStamp& stamp = g_drawnStamps[handle];
        const std::uint32_t serial = g_drawSerial.load(std::memory_order_acquire);
        const bool sameSerial = stamp.model.load(std::memory_order_relaxed) == model &&
                                stamp.serial.load(std::memory_order_relaxed) == serial;
        stamp.writes.store(sameSerial ? stamp.writes.load(std::memory_order_relaxed) + 1 : 1,
                           std::memory_order_relaxed);
        std::uint32_t viewSerial = 0;
        const bool mainView = MainViewSerial(view, viewSerial);
        stamp.view.store(view, std::memory_order_relaxed);
        stamp.model.store(model, std::memory_order_relaxed);
        stamp.viewSerial.store(viewSerial, std::memory_order_relaxed);
        stamp.mainView.store(mainView ? 1u : 0u, std::memory_order_relaxed);
        stamp.serial.store(serial, std::memory_order_release);
        g_drawnStamped.fetch_add(1, std::memory_order_relaxed);
        if (mainView) {
            g_drawnStampedMain.fetch_add(1, std::memory_order_relaxed);
        }
        if (sameSerial) {
            g_drawnRewritten.fetch_add(1, std::memory_order_relaxed);
        }
    }
    g_originalModelMatrices(mv, mvp, model, view, a5, a6, a7);
    const std::uintptr_t site =
        reinterpret_cast<std::uintptr_t>(_ReturnAddress()) - g_executableBase;
    if (site == kSteamDrawMatricesReturnRva && model != nullptr) {
        std::uint16_t handle = 0;
        memcpy(&handle, static_cast<const unsigned char*>(model) + kRenderModelHandleOffset,
               sizeof(handle));
        DrawMatrices& entry = g_drawMatrices[handle];
        const std::uint32_t serial = g_drawSerial.load(std::memory_order_acquire);
        LockDrawMatrices(entry);
        const bool repeat = entry.model == model && entry.serial == serial;
        entry.writes = repeat ? entry.writes + 1 : 1;
        entry.model = model;
        entry.view = view;
        entry.serial = serial;
        memcpy(entry.mv, mv, sizeof(entry.mv));
        memcpy(entry.mvp, mvp, sizeof(entry.mvp));
        entry.args[0] = a5;
        entry.args[1] = a6;
        entry.args[2] = a7;
        entry.lock.store(0, std::memory_order_release);
        g_drawCalls.fetch_add(1, std::memory_order_relaxed);
        if (view == g_mainViewDef.load(std::memory_order_relaxed)) {
            g_drawCallsMain.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_drawLastOtherView.store(view, std::memory_order_relaxed);
        }
        if (repeat) {
            g_drawCallsRepeat.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (site != kSteamGatherMatricesReturnRva) {
        g_drawCallsOtherSite.fetch_add(1, std::memory_order_relaxed);
    }
}

bool InstallModelMatricesHook() {
    if (g_layout != &kSteamLayout) {
        return false;
    }
    auto* entry = reinterpret_cast<unsigned char*>(g_executableBase + kSteamModelMatricesRva);
    if (memcmp(entry, kSteamModelMatricesBytes, sizeof(kSteamModelMatricesBytes)) != 0) {
        Log("Drawn-view hook not installed: 0x340410 does not match this build.");
        return false;
    }
    g_drawnStamps.reset(new DrawnStamp[kRenderWorldExportMaxHandles]);
    g_drawMatrices.reset(new DrawMatrices[kRenderWorldExportMaxHandles]);
    auto* trampoline = AllocateHookTrampoline();
    if (trampoline == nullptr) {
        return false;
    }
    // 14 bytes: two home-area stores and three pushes, relative to the
    // trampoline's entry rsp exactly as at the original; nothing RIP-relative.
    memcpy(trampoline, entry, sizeof(kSteamModelMatricesBytes));
    WriteAbsoluteIndirectJump(trampoline + sizeof(kSteamModelMatricesBytes),
                              entry + sizeof(kSteamModelMatricesBytes));
    FlushInstructionCache(GetCurrentProcess(), trampoline, 0x40);
    unsigned char patch[sizeof(kSteamModelMatricesBytes)];
    WriteAbsoluteIndirectJump(patch, reinterpret_cast<const void*>(&HookModelMatrices));
    DWORD oldProtection = 0;
    if (!VirtualProtect(entry, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtection)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    g_originalModelMatrices = reinterpret_cast<ModelMatricesFn>(trampoline);
    RegisterTrampolineUnwind(trampoline, entry, "drawn-view");
    memcpy(entry, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(patch), oldProtection, &ignored);
    Log("Installed the drawn-view hook at RVA 0x340410.");
    return true;
}

// ---------------------------------------------------------------------------
// Draw ownership at the source. Every model and static-world draw is
// recorded on a render job thread into that job's deferred context, in
// order, and a D3D11 hook's draw callback runs synchronously inside the
// DrawIndexed* call on that same thread. So the plugin sets a thread-local
// owner just before the engine records a surface's draw and clears it after;
// D2RW_CurrentDrawOwner, called from the draw callback, returns exactly the
// draw's owner, with no matrix matching. (re-corpus notes/dyn-model-gather.md,
// draw path 0x319900 -> 0x2BB550 -> 0x2BB470 -> 0x2BB720)
// ---------------------------------------------------------------------------
struct D2RWDrawOwner {
    std::uint32_t version;        // 1
    std::uint32_t kind;           // 1 render model surface, 2 static world batch
    const void* model;            // render model (kind 1) or arkStaticWorldModel (kind 2)
    const void* drawSurface;      // kind 1: the engine's drawSurface (+8 model, +0x10 geometry)
    std::uint32_t handle;         // kind 1: model handle (+0x1C18), D2RWModel index
    std::uint32_t flushSerial;    // newest flush serial when the draw was recorded
    std::uint32_t viewSerial;     // kind 1: main-view serial its matrices were built for, else 0
    std::uint32_t entry;          // kind 2: draw entry index (model+0x228 table)
    std::uint32_t firstInstance;  // kind 2: instanceBufferIndex position of instance 0 (u16 item+4 + list base)
    std::uint32_t instanceCount;  // kind 2
    // Version 2 (D2RW_CurrentDrawOwnerEx): kind 2's static-world instance ids,
    // instanceIds[0 .. instanceCount), u32 each: the CPU list 0x2A1BE0 copied
    // into instanceBufferIndex. Valid during the draw callback only; null when
    // unknown.
    const std::uint32_t* instanceIds;
    std::uint32_t staticPass;     // kind 2: 0 worldOpaque, 1 worldOpaqueWind, 2 worldDecal,
                                  // 3 sun shadow (0x2A3C70), 4-6 local-light shadow
                                  // (0x2A3080 / 0x2A2490 / 0x2A4850), 7-20 the other
                                  // static recorders (kSteamStaticDrawSites order)
    std::uint16_t view;           // 0 main view, 1 sun shadow cascade, 2 local-light shadow
    std::uint16_t viewIndex;      // view 1: cascade; view 2: local-light shadow slot
};
static_assert(sizeof(D2RWDrawOwner) == 64, "D2RWDrawOwner layout");
constexpr std::size_t kD2RWDrawOwnerV1Size = 48;

thread_local D2RWDrawOwner t_drawOwner{};
thread_local bool t_drawOwnerSet = false;
std::atomic<std::uint64_t> g_drawOwnerSets{0};

void SetModelDrawOwner(const void* drawSurface) {
    const void* model = ReadAt<const void*>(static_cast<const unsigned char*>(drawSurface), 8);
    D2RWDrawOwner& owner = t_drawOwner;
    owner.version = 2;
    owner.kind = 1;
    owner.model = model;
    owner.drawSurface = drawSurface;
    owner.handle = 0;
    owner.viewSerial = 0;
    if (model != nullptr) {
        std::uint16_t handle = 0;
        memcpy(&handle, static_cast<const unsigned char*>(model) + kRenderModelHandleOffset,
               sizeof(handle));
        owner.handle = handle;
        if (g_drawnStamps) {
            const DrawnStamp& stamp = g_drawnStamps[handle];
            if (stamp.model.load(std::memory_order_relaxed) == model &&
                stamp.mainView.load(std::memory_order_relaxed) != 0) {
                owner.viewSerial = stamp.viewSerial.load(std::memory_order_relaxed);
            }
        }
    }
    owner.flushSerial = g_drawSerial.load(std::memory_order_relaxed);
    owner.entry = 0;
    owner.firstInstance = 0;
    owner.instanceCount = 0;
    owner.instanceIds = nullptr;
    owner.staticPass = 0;
    owner.view = 0;
    owner.viewIndex = 0;
    t_drawOwnerSet = true;
    g_drawOwnerSets.fetch_add(1, std::memory_order_relaxed);
}

void ClearDrawOwner() {
    t_drawOwnerSet = false;
}

// Model surface draws: 0x319900(rcx draw-state cache, rdx, r8 drawSurface,
// r9, four stack args: byte, pointer, flags, float; void) records exactly one
// draw (one 0x2BB550 call, no loop, no re-entry), so the owner is set for the
// whole call and cleared after. Stack args are forwarded as raw 8-byte slots.
constexpr std::uintptr_t kSteamModelSurfaceDrawRva = 0x319900;
constexpr unsigned char kSteamModelSurfaceDrawBytes[19] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00};
using ModelSurfaceDrawFn = void(__fastcall*)(void*, void*, void*, void*, std::uint64_t,
                                            std::uint64_t, std::uint64_t, std::uint64_t);
ModelSurfaceDrawFn g_originalModelSurfaceDraw = nullptr;

extern "C" void __fastcall HookModelSurfaceDraw(void* state, void* b, void* drawSurface, void* d,
                                                std::uint64_t e, std::uint64_t f,
                                                std::uint64_t g, std::uint64_t h) {
    if (drawSurface != nullptr) {
        SetModelDrawOwner(drawSurface);
    }
    g_originalModelSurfaceDraw(state, b, drawSurface, d, e, f, g, h);
    ClearDrawOwner();
}

bool InstallModelSurfaceDrawHook() {
    if (g_layout != &kSteamLayout) {
        return false;
    }
    auto* entry = reinterpret_cast<unsigned char*>(g_executableBase + kSteamModelSurfaceDrawRva);
    if (memcmp(entry, kSteamModelSurfaceDrawBytes, sizeof(kSteamModelSurfaceDrawBytes)) != 0) {
        Log("Draw-owner hook not installed: 0x319900 does not match this build.");
        return false;
    }
    auto* trampoline = AllocateHookTrampoline();
    if (trampoline == nullptr) {
        return false;
    }
    // 19 bytes: seven pushes and sub rsp,90h; nothing RIP-relative.
    memcpy(trampoline, entry, sizeof(kSteamModelSurfaceDrawBytes));
    WriteAbsoluteIndirectJump(trampoline + sizeof(kSteamModelSurfaceDrawBytes),
                              entry + sizeof(kSteamModelSurfaceDrawBytes));
    FlushInstructionCache(GetCurrentProcess(), trampoline, 0x40);
    unsigned char patch[sizeof(kSteamModelSurfaceDrawBytes)];
    memset(patch, 0x90, sizeof(patch));
    WriteAbsoluteIndirectJump(patch, reinterpret_cast<const void*>(&HookModelSurfaceDraw));
    DWORD oldProtection = 0;
    if (!VirtualProtect(entry, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtection)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    g_originalModelSurfaceDraw = reinterpret_cast<ModelSurfaceDrawFn>(trampoline);
    RegisterTrampolineUnwind(trampoline, entry, "draw-owner");
    memcpy(entry, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(patch), oldProtection, &ignored);
    Log("Installed the draw-owner hook at RVA 0x319900.");
    return true;
}

// Static-world batches. Three recorders share one template and draw one
// DrawIndexedInstanced per list item: worldOpaque 0x2A1BE0, worldOpaqueWind
// 0x2A12A0 and worldDecal 0x2A0140 (re-corpus notes/dyn-model-gather.md).
// At each draw site: item = *[rbp+cursor] (advanced only after the draw),
// entry = u16 [item+0], instance count = u32 [rbp+count], model = [rbp+150h]
// (rcx home), instanceBufferOffset = u16 [item+4] + [rbp+base]. Each call
// memcpy's its first item's idList (+0x10, u32) whole into
// instanceBufferIndex at 0 and indexes it per item, so every item of a list
// shares that idList and instance k of a draw is
// instanceBuffer[idList[firstInstance + k]].
//
// The draw is issued with its original return address, inside the exe: the
// site (ctx mov; call [rax+0A0h], 9 bytes) jumps to a stub that sets the
// owner, restores the argument registers, loads the context and does
// push [returnSite]; jmp [rax+0A0h]. So D3D, ReShade and Luma run under the
// game's own frame (its RUNTIME_FUNCTION and C++ EH state, which is 1 at
// all three return sites) exactly as without the hook. The return site
// (test reg,reg; je rel8, 5 bytes, no branch targets inside, no
// RIP-relative operands) jumps to a second stub that clears the owner and
// replays the test and je with absolute targets. Nothing that can throw runs
// on either stub's frame.
struct StaticDrawSite {
    const char* name;
    std::uintptr_t callRva;       // call [rax+0A0h] (6 bytes)
    std::uint8_t contextMovLength;  // 3: mov rcx,<ctx> right before the call (patched too); 0: rcx live
    unsigned char contextMov[3];
    unsigned char returnTest[3];  // test reg,reg at callRva+6
    std::uint8_t jeDisp8;         // je rel8 after it
    std::uint16_t modelOffset;    // rbp-relative model home; kModelInR13: model in r13
    std::uint8_t cursorOffset;    // rbp-relative item cursor
    std::uint8_t countOffset;     // rbp-relative u32 instance count
    std::uint8_t baseOffset;      // rbp-relative instanceBufferIndex base; kNoBase: 0
};
constexpr std::uint16_t kModelInR13 = 0xFFFF;
constexpr std::uint8_t kNoBase = 0xFF;
constexpr unsigned char kMovRcxRdi[3] = {0x48, 0x8B, 0xCF};
constexpr unsigned char kTestR12[3] = {0x4D, 0x85, 0xE4};
constexpr unsigned char kTestR13[3] = {0x4D, 0x85, 0xED};
// staticPass = index in this table. 0-2 are the world recorders, 7+ the
// other recorders on the same template (re-corpus notes/unowned-draws.md);
// 3-6 are the shadow recorders (separate scheme below).
constexpr StaticDrawSite kSteamStaticDrawSites[] = {
    {"worldOpaque", 0x2A23B4, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x150, 0x30, 0x3C, 0x40},
    {"worldOpaqueWind", 0x2A1AF0, 3, {0x49, 0x8B, 0xCE}, {0x4D, 0x85, 0xED}, 0x11, 0x150, 0x20, 0x28, 0x2C},
    {"worldDecal", 0x2A0914, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x150, 0x30, 0x3C, 0x40},
    {nullptr}, {nullptr}, {nullptr}, {nullptr},  // 3-6: shadow recorders
    {"forward 0x2A09F0", 0x2A11C4, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x150, 0x30, 0x3C, 0x40},
    {"depthAlphaLit 0x29A270", 0x29AAB0, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x160, 0x48, 0x50, 0x54},
    {"depthAlphaLit 0x29C600", 0x29CE22, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x160, 0x38, 0x40, 0x48},
    {"depth 0x29ABA0", 0x29B2EB, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, kModelInR13, 0x28, 0x3C, 0x38},
    {"depthPass 0x29B3E0", 0x29BC4B, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, kModelInR13, 0x30, 0x38, 0x3C},
    {"depthPass 0x29BD30", 0x29C522, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x150, 0x30, 0x44, 0x40},
    {"depth 0x29CF10", 0x29D6D3, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x150, 0x30, 0x3C, 0x40},
    {"depth 0x29D7B0", 0x29DEBC, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x130, 0x20, 0x30, 0x28},
    {"darkvision 0x29DFB0", 0x29E6BC, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x130, 0x20, 0x30, 0x28},
    {"darkvision 0x2A5440", 0x2A5BAB, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x140, 0x28, 0x58, 0x5C},
    {"alphaLit 0x29E7B0", 0x29EF96, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x150, 0x30, 0x3C, 0x40},
    {"alphaLit 0x29F070", 0x29F79D, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x130, 0x18, 0x28, 0x2C},
    {"water 0x29F890", 0x2A0064, 3, {0x48, 0x8B, 0xCF}, {0x4D, 0x85, 0xE4}, 0x12, 0x150, 0x30, 0x3C, 0x40},
    {"postTonemap 0x2AA9C0", 0x2AAF95, 0, {0, 0, 0}, {0x4D, 0x85, 0xED}, 0x11, 0xE0, 0x48, 0x44, kNoBase},
};
constexpr std::size_t kStaticDrawSiteCount = std::size(kSteamStaticDrawSites);
std::atomic<std::uint64_t> g_staticOwnerSets[kStaticDrawSiteCount]{};
std::atomic<std::uint64_t> g_staticOwnerNoInstanceSlot{0};
std::atomic<std::uint64_t> g_staticOwnerNoIds{0};

// The split-render mod (Dishonored2SplitRender.asi) owns these functions'
// entries and runs the bodies per sub-range; chunks 1..N-1 pass a per-thread
// copy of the static world model head, so [rbp+150h] is the copy there. Its
// export maps the calling thread's copy back to the original while that
// chunk's body runs (input otherwise). Resolved once on the first static
// draw, when every ASI is loaded; absent module means nothing to map.
using SplitSourceModelFn = const void*(__cdecl*)(const void*);
std::atomic<SplitSourceModelFn> g_splitSourceModel{nullptr};
std::atomic<bool> g_splitSourceModelResolved{false};

const void* SplitSourceModel(const void* model) {
    if (!g_splitSourceModelResolved.load(std::memory_order_acquire)) {
        HMODULE split = GetModuleHandleW(L"Dishonored2SplitRender.asi");
        g_splitSourceModel.store(
            split != nullptr ? reinterpret_cast<SplitSourceModelFn>(
                                   GetProcAddress(split, "D2Split_SourceModel"))
                             : nullptr,
            std::memory_order_relaxed);
        g_splitSourceModelResolved.store(true, std::memory_order_release);
    }
    const SplitSourceModelFn map = g_splitSourceModel.load(std::memory_order_relaxed);
    return map != nullptr ? map(model) : model;
}

void SetStaticDrawOwnerUnguarded(const unsigned char* frame, const StaticDrawSite& site,
                                 std::uint32_t pass, const void* r13) {
    const auto* cursor = ReadAt<const unsigned char* const*>(frame, site.cursorOffset);
    const unsigned char* item = cursor != nullptr ? *cursor : nullptr;
    D2RWDrawOwner& owner = t_drawOwner;
    owner.version = 2;
    owner.kind = 2;
    owner.model = SplitSourceModel(site.modelOffset == kModelInR13
                                       ? r13
                                       : ReadAt<const void*>(frame, site.modelOffset));
    owner.drawSurface = item;
    owner.handle = 0;
    owner.flushSerial = g_drawSerial.load(std::memory_order_relaxed);
    owner.viewSerial = 0;
    owner.entry = item != nullptr ? ReadAt<std::uint16_t>(item, 0) : 0;
    owner.instanceCount = ReadAt<std::uint32_t>(frame, site.countOffset);
    owner.instanceIds = nullptr;
    owner.staticPass = pass;
    owner.view = 0;
    owner.viewIndex = 0;
    if (item != nullptr) {
        owner.firstInstance =
            ReadAt<std::uint16_t>(item, 4) +
            (site.baseOffset == kNoBase ? 0 : ReadAt<std::uint32_t>(frame, site.baseOffset));
        // The list's shared idList, read from the drawn item (see above).
        const unsigned char* idList = ReadAt<const unsigned char*>(item, 0x10);
        const auto* ids = idList != nullptr ? ReadAt<const std::uint32_t*>(idList, 0) : nullptr;
        const std::uint32_t idCount = idList != nullptr ? ReadAt<std::uint32_t>(idList, 8) & 0xFFFFFF : 0;
        if (ids != nullptr && owner.firstInstance + owner.instanceCount <= idCount) {
            owner.instanceIds = ids + owner.firstInstance;
        } else {
            g_staticOwnerNoIds.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        owner.firstInstance = 0xFFFFFFFFu;
        g_staticOwnerNoInstanceSlot.fetch_add(1, std::memory_order_relaxed);
    }
    t_drawOwnerSet = true;
}

extern "C" void __fastcall SetStaticDrawOwner(const unsigned char* frame, std::uint32_t pass,
                                              const void* r13) {
    __try {
        if (pass < kStaticDrawSiteCount && kSteamStaticDrawSites[pass].name != nullptr) {
            SetStaticDrawOwnerUnguarded(frame, kSteamStaticDrawSites[pass], pass, r13);
            g_staticOwnerSets[pass].fetch_add(1, std::memory_order_relaxed);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t_drawOwnerSet = false;
    }
}

extern "C" void __fastcall ClearStaticDrawOwner() {
    t_drawOwnerSet = false;
}

struct StubBuilder {
    std::vector<unsigned char> code;
    std::vector<std::pair<std::size_t, std::size_t>> fixups;  // (disp32 position, slot)
    void emit(std::initializer_list<unsigned char> bytes) { code.insert(code.end(), bytes); }
    void emitImm32(std::uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            code.push_back(static_cast<unsigned char>(value >> (8 * i)));
        }
    }
    void emitImm64(std::uint64_t value) {
        for (int i = 0; i < 8; ++i) {
            code.push_back(static_cast<unsigned char>(value >> (8 * i)));
        }
    }
    void emitRip(std::initializer_list<unsigned char> opcode, std::size_t slot) {
        emit(opcode);
        fixups.emplace_back(code.size(), slot);
        emitImm32(0);
    }
    // Writes code then 8-byte slots; returns the stub or nullptr.
    unsigned char* Commit(std::uintptr_t nearAddress, const std::uintptr_t* slots, std::size_t slotCount) {
        const std::size_t slotBase = AlignUp(code.size(), 8);
        if (slotBase + 8 * slotCount > 0x1000) {
            return nullptr;
        }
        for (const auto& [at, slot] : fixups) {
            const std::int32_t disp = static_cast<std::int32_t>(slotBase + 8 * slot - (at + 4));
            memcpy(code.data() + at, &disp, sizeof(disp));
        }
        auto* stub = static_cast<unsigned char*>(AllocateRelayNear(nearAddress));
        if (stub == nullptr) {
            return nullptr;
        }
        memcpy(stub, code.data(), code.size());
        memcpy(stub + slotBase, slots, 8 * slotCount);
        FlushInstructionCache(GetCurrentProcess(), stub, slotBase + 8 * slotCount);
        return stub;
    }
};

std::uint64_t StaticOwnerSetsFrom(std::size_t first) {
    std::uint64_t total = 0;
    for (std::size_t i = first; i < kStaticDrawSiteCount; ++i) {
        total += g_staticOwnerSets[i].load(std::memory_order_relaxed);
    }
    return total;
}

bool PatchJumpRel32(unsigned char* at, std::size_t length, const void* target) {
    unsigned char patch[16];
    memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const std::int64_t rel = reinterpret_cast<std::intptr_t>(target) -
                             (reinterpret_cast<std::intptr_t>(at) + 5);
    if (length < 5 || length > sizeof(patch) || rel < INT32_MIN || rel > INT32_MAX) {
        return false;
    }
    const std::int32_t rel32 = static_cast<std::int32_t>(rel);
    memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD oldProtection = 0;
    if (!VirtualProtect(at, length, PAGE_EXECUTE_READWRITE, &oldProtection)) {
        return false;
    }
    memcpy(at, patch, length);
    FlushInstructionCache(GetCurrentProcess(), at, length);
    DWORD ignored = 0;
    VirtualProtect(at, length, oldProtection, &ignored);
    return true;
}

bool InstallStaticDrawSite(std::uint32_t pass) {
    const StaticDrawSite& d = kSteamStaticDrawSites[pass];
    auto* call = reinterpret_cast<unsigned char*>(g_executableBase + d.callRva);
    auto* site = call - d.contextMovLength;
    auto* ret = call + 6;
    const unsigned char callBytes[6] = {0xFF, 0x90, 0xA0, 0x00, 0x00, 0x00};
    const unsigned char returnBytes[5] = {d.returnTest[0], d.returnTest[1], d.returnTest[2],
                                          0x74, d.jeDisp8};
    if ((d.contextMovLength != 0 && memcmp(site, d.contextMov, d.contextMovLength) != 0) ||
        memcmp(call, callBytes, sizeof(callBytes)) != 0 ||
        memcmp(ret, returnBytes, sizeof(returnBytes)) != 0) {
        Log("Static draw-owner hook (%s) not installed: bytes do not match this build.", d.name);
        return false;
    }
    enum : std::size_t { kSetFn, kClearFn, kReturnSite, kJeTarget, kFallThrough, kSlotCount };
    StubBuilder b;
    // Set stub, entered by jmp from the site (rsp 16-aligned; draw args in
    // rax/rcx/rdx/r8/r9 and [rsp+20h]/[rsp+28h], rcx reloaded below when the
    // site's mov rcx,<ctx> was patched over).
    const std::size_t setStub = b.code.size();
    b.emit({0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51});  // push rax, rcx, rdx, r8, r9
    b.emit({0x48, 0x83, 0xEC, 0x28});                    // sub rsp,28h  (aligned)
    b.emit({0x48, 0x89, 0xE9});                          // mov rcx,rbp  (frame)
    b.emit({0xBA});                                      // mov edx,pass
    b.emitImm32(pass);
    b.emit({0x4D, 0x89, 0xE8});                          // mov r8,r13
    b.emitRip({0xFF, 0x15}, kSetFn);                     // call [rip+SetStaticDrawOwner]
    b.emit({0x48, 0x83, 0xC4, 0x28});                    // add rsp,28h
    b.emit({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58});  // pop r9, r8, rdx, rcx, rax
    if (d.contextMovLength != 0) {
        b.emit({d.contextMov[0], d.contextMov[1], d.contextMov[2]});  // mov rcx,<ctx>
    }
    b.emitRip({0xFF, 0x35}, kReturnSite);                // push [rip+returnSite]
    b.emit({0xFF, 0xA0, 0xA0, 0x00, 0x00, 0x00});        // jmp [rax+0A0h]  (DrawIndexedInstanced)
    // Clear stub, entered by jmp from the return site (rsp aligned; volatile
    // registers dead after the void call; flags rebuilt by the replayed test).
    const std::size_t clearStub = b.code.size();
    b.emit({0x48, 0x83, 0xEC, 0x20});                    // sub rsp,20h
    b.emitRip({0xFF, 0x15}, kClearFn);                   // call [rip+ClearStaticDrawOwner]
    b.emit({0x48, 0x83, 0xC4, 0x20});                    // add rsp,20h
    b.emit({d.returnTest[0], d.returnTest[1], d.returnTest[2]});  // test reg,reg
    b.emit({0x75, 0x06});                                // jne +6
    b.emitRip({0xFF, 0x25}, kJeTarget);                  // jmp [rip+jeTarget]
    b.emitRip({0xFF, 0x25}, kFallThrough);               // jmp [rip+returnSite+5]
    const std::uintptr_t slots[kSlotCount] = {
        reinterpret_cast<std::uintptr_t>(&SetStaticDrawOwner),
        reinterpret_cast<std::uintptr_t>(&ClearStaticDrawOwner),
        reinterpret_cast<std::uintptr_t>(ret),
        reinterpret_cast<std::uintptr_t>(ret) + sizeof(returnBytes) + d.jeDisp8,
        reinterpret_cast<std::uintptr_t>(ret) + sizeof(returnBytes),
    };
    unsigned char* stub = b.Commit(reinterpret_cast<std::uintptr_t>(site), slots, kSlotCount);
    if (stub == nullptr) {
        Log("Static draw-owner hook (%s) not installed: no stub memory near the site.", d.name);
        return false;
    }
    // Return site first: until the site jumps to the set stub, only the
    // game's own returns reach the clear stub, which only clears.
    if (!PatchJumpRel32(ret, sizeof(returnBytes), stub + clearStub)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        Log("Static draw-owner hook (%s) not installed: return site patch failed.", d.name);
        return false;
    }
    if (!PatchJumpRel32(site, d.contextMovLength + sizeof(callBytes), stub + setStub)) {
        Log("Static draw-owner hook (%s): site patch failed; return site stays hooked (clears only).",
            d.name);
        return false;
    }
    Log("Installed the static draw-owner hook (%s) at RVA 0x%llX.", d.name,
        static_cast<unsigned long long>(d.callRva));
    return true;
}

void InstallStaticDrawOwnerHooks() {
    if (g_layout != &kSteamLayout) {
        return;
    }
    for (std::uint32_t pass = 0; pass < kStaticDrawSiteCount; ++pass) {
        if (kSteamStaticDrawSites[pass].name != nullptr) {
            InstallStaticDrawSite(pass);
        }
    }
}

// ---------------------------------------------------------------------------
// Shadow-map draw owners (re-corpus notes/shadow-draws.md).
//
// SHADOWS_WORLD/SHADOWS_DYNAMIC jobs jmp to 0x32D4B0(job, dyn); the job's
// slot [job+0xF8] picks the view: slot < sun cascade count (u32
// exe+0x397A2F8) is sun cascade `slot`, else local-light slot
// `slot - cascades`. A C++ wrapper on 0x32D4B0 stashes that per thread for
// the job's duration; every shadow draw of the job runs inside it on the
// same thread.
//
// Dynamic and skinned casters: 0x328C60 and 0x329120 loop over 0x30-byte
// caster records (COLLECT_DYNAMIC_CASTERS 0x330020) at rsi+rbx and call
// 0x2BB550 once per record (E8 at 0x329079 / 0x3294B7). Record +0 is the
// model surface entry (0x2BB550's r8), +8 is model+0x20. The call is
// retargeted to a set stub that tail-jumps to 0x2BB550, so 0x2BB550 returns
// straight into the exe; the return site (mov rdx,[rbx+rsi+18h], 5 bytes)
// jumps to a clear stub that replays it.
//
// Static world: 0x2A3C70 (sun) and 0x2A3080 / 0x2A2490 / 0x2A4850 (local
// lights) draw one DrawIndexedInstanced per batch (call [rax+0A0h] at the
// site, rcx/rdx/r8/r9/rax live). Batch cursor [rbp+60h] (r12 holds it in
// the loop but is reused for the IA arrays around the draw): entry i32 [r12-0Eh],
// first u32 [r12-0Ah], end u32 [r12-6]; count = end - first; model r13;
// instanceBufferOffset = [rbp+10h] (0: +0x178 is zeroed before the upload)
// + first. The uploaded ids are the thread's scratch idList
// TlsGetValue(*(u32*)(exe+0x32D14E0)) (data +0, count +8 & 0xFFFFFF, u32),
// read from the TEB so LastError is untouched. The site jumps to a stub that
// sets the owner and issues the draw as push [return]; jmp [rax+0A0h]; the
// return site (cmp byte [rip+x],0, 7 bytes; je follows) jumps to a stub
// that clears the owner and replays the cmp with its absolute address.
// ---------------------------------------------------------------------------
constexpr std::uintptr_t kSteamShadowJobRva = 0x32D4B0;
constexpr unsigned char kSteamShadowJobBytes[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x60, 0x48, 0x8B, 0x41, 0x70, 0x48, 0x8B, 0xD9, 0x48, 0x85, 0xC0};
constexpr std::uintptr_t kSteamShadowCascadeCountRva = 0x397A2F8;
constexpr std::uintptr_t kSteamShadowIdListTlsRva = 0x32D14E0;
constexpr std::uintptr_t kSteamShadowDrawRva = 0x2BB550;

thread_local std::uint16_t t_shadowView = 0;       // 0 none, 1 sun cascade, 2 local light
thread_local std::uint16_t t_shadowViewIndex = 0;

using ShadowJobFn = std::uint64_t(__fastcall*)(void*, std::uint64_t);
ShadowJobFn g_originalShadowJob = nullptr;
std::atomic<std::uint64_t> g_shadowJobs{0};

extern "C" std::uint64_t __fastcall HookShadowJob(void* job, std::uint64_t dynamic) {
    std::uint16_t view = 0;
    std::uint16_t index = 0;
    __try {
        const std::uint32_t slot = ReadAt<std::uint32_t>(static_cast<const unsigned char*>(job), 0xF8);
        const std::uint32_t cascades = ReadAt<std::uint32_t>(
            reinterpret_cast<const unsigned char*>(g_executableBase), kSteamShadowCascadeCountRva);
        view = slot < cascades ? 1 : 2;
        index = static_cast<std::uint16_t>(slot < cascades ? slot : slot - cascades);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        view = 0;
    }
    t_shadowView = view;
    t_shadowViewIndex = index;
    g_shadowJobs.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t result = g_originalShadowJob(job, dynamic);
    t_shadowView = 0;
    t_shadowViewIndex = 0;
    return result;
}

std::atomic<std::uint64_t> g_shadowOwnerSets[2]{};  // [0] dynamic casters, [1] static batches
std::atomic<std::uint64_t> g_shadowOwnerNoView{0};
std::atomic<std::uint64_t> g_shadowOwnerNoIds{0};
std::atomic<std::uint64_t> g_shadowOwnerNoModel{0};

void SetShadowView(D2RWDrawOwner& owner) {
    owner.view = t_shadowView;
    owner.viewIndex = t_shadowViewIndex;
    if (owner.view == 0) {
        g_shadowOwnerNoView.fetch_add(1, std::memory_order_relaxed);
    }
}

extern "C" void __fastcall SetShadowCasterOwner(const unsigned char* record) {
    __try {
        D2RWDrawOwner& owner = t_drawOwner;
        const unsigned char* surface = ReadAt<const unsigned char*>(record, 0);
        const unsigned char* model20 = ReadAt<const unsigned char*>(record, 8);
        const unsigned char* model = model20 != nullptr ? model20 - 0x20 : nullptr;
        owner.version = 2;
        owner.kind = 1;
        owner.model = model;
        owner.drawSurface = surface;
        owner.handle = model != nullptr ? ReadAt<std::uint16_t>(model, kRenderModelHandleOffset) : 0;
        owner.flushSerial = g_drawSerial.load(std::memory_order_relaxed);
        owner.viewSerial = 0;
        owner.entry = 0;
        owner.firstInstance = 0;
        owner.instanceCount = 0;
        owner.instanceIds = nullptr;
        owner.staticPass = 0;
        SetShadowView(owner);
        if (model == nullptr) {
            g_shadowOwnerNoModel.fetch_add(1, std::memory_order_relaxed);
        }
        t_drawOwnerSet = true;
        g_shadowOwnerSets[0].fetch_add(1, std::memory_order_relaxed);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t_drawOwnerSet = false;
    }
}

const unsigned char* ThreadTlsValue(std::uint32_t index) {
    // TEB TlsSlots (+0x1480, 64 entries) / TlsExpansionSlots (+0x1780).
    const auto* teb = reinterpret_cast<const unsigned char*>(NtCurrentTeb());
    if (index < 64) {
        return ReadAt<const unsigned char*>(teb, 0x1480 + 8 * static_cast<std::size_t>(index));
    }
    const auto* expansion = ReadAt<const unsigned char* const*>(teb, 0x1780);
    return expansion != nullptr && index < 64 + 1024 ? expansion[index - 64] : nullptr;
}

extern "C" void __fastcall SetShadowStaticOwner(const unsigned char* frame, const unsigned char* cursor,
                                                const void* model, std::uint32_t pass) {
    __try {
        D2RWDrawOwner& owner = t_drawOwner;
        const std::uint32_t first = ReadAt<std::uint32_t>(cursor - 0xA, 0);
        const std::uint32_t end = ReadAt<std::uint32_t>(cursor - 6, 0);
        owner.version = 2;
        owner.kind = 2;
        owner.model = model;
        owner.drawSurface = cursor;
        owner.handle = 0;
        owner.flushSerial = g_drawSerial.load(std::memory_order_relaxed);
        owner.viewSerial = 0;
        owner.entry = static_cast<std::uint32_t>(ReadAt<std::int32_t>(cursor - 0xE, 0));
        owner.instanceCount = end - first;
        owner.firstInstance = ReadAt<std::uint32_t>(frame, 0x10) + first;
        owner.instanceIds = nullptr;
        owner.staticPass = pass;
        SetShadowView(owner);
        const std::uint32_t tlsIndex = ReadAt<std::uint32_t>(
            reinterpret_cast<const unsigned char*>(g_executableBase), kSteamShadowIdListTlsRva);
        const unsigned char* list = ThreadTlsValue(tlsIndex);
        const auto* ids = list != nullptr ? ReadAt<const std::uint32_t*>(list, 0) : nullptr;
        const std::uint32_t idCount = list != nullptr ? ReadAt<std::uint32_t>(list, 8) & 0xFFFFFF : 0;
        if (ids != nullptr && owner.firstInstance + owner.instanceCount <= idCount) {
            owner.instanceIds = ids + owner.firstInstance;
        } else {
            g_shadowOwnerNoIds.fetch_add(1, std::memory_order_relaxed);
        }
        t_drawOwnerSet = true;
        g_shadowOwnerSets[1].fetch_add(1, std::memory_order_relaxed);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t_drawOwnerSet = false;
    }
}

bool PatchCallRel32(unsigned char* at, const void* target) {
    const std::int64_t rel = reinterpret_cast<std::intptr_t>(target) -
                             (reinterpret_cast<std::intptr_t>(at) + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        return false;
    }
    unsigned char patch[5] = {0xE8};
    const std::int32_t rel32 = static_cast<std::int32_t>(rel);
    memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD oldProtection = 0;
    if (!VirtualProtect(at, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtection)) {
        return false;
    }
    memcpy(at, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), at, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(at, sizeof(patch), oldProtection, &ignored);
    return true;
}

// Dynamic caster loop: site = E8 call 0x2BB550, return = mov rdx,[rbx+rsi+18h].
bool InstallShadowCasterSite(const char* name, std::uintptr_t siteRva) {
    auto* site = reinterpret_cast<unsigned char*>(g_executableBase + siteRva);
    auto* ret = site + 5;
    const unsigned char returnBytes[5] = {0x48, 0x8B, 0x54, 0x33, 0x18};
    std::int32_t rel = 0;
    memcpy(&rel, site + 1, sizeof(rel));
    if (site[0] != 0xE8 ||
        reinterpret_cast<std::uintptr_t>(ret) + rel != g_executableBase + kSteamShadowDrawRva ||
        memcmp(ret, returnBytes, sizeof(returnBytes)) != 0) {
        Log("Shadow owner hook (%s) not installed: bytes do not match this build.", name);
        return false;
    }
    enum : std::size_t { kSet, kClear, kDraw, kBack, kSlots };
    StubBuilder b;
    // Set stub: called in place of 0x2BB550 (rsp = 8 mod 16, args in
    // rcx/rdx/r8/r9 and [rsp+28h]/[rsp+30h]); tail-jumps to it.
    const std::size_t setStub = b.code.size();
    b.emit({0x51, 0x52, 0x41, 0x50, 0x41, 0x51});  // push rcx, rdx, r8, r9
    b.emit({0x48, 0x83, 0xEC, 0x28});              // sub rsp,28h  (aligned)
    b.emit({0x48, 0x8D, 0x0C, 0x1E});              // lea rcx,[rsi+rbx]  (caster record)
    b.emitRip({0xFF, 0x15}, kSet);                 // call [rip+SetShadowCasterOwner]
    b.emit({0x48, 0x83, 0xC4, 0x28});              // add rsp,28h
    b.emit({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59});  // pop r9, r8, rdx, rcx
    b.emitRip({0xFF, 0x25}, kDraw);                // jmp [rip+0x2BB550]
    // Clear stub at the return site (rsp aligned); keeps rax.
    const std::size_t clearStub = b.code.size();
    b.emit({0x50});                                // push rax
    b.emit({0x48, 0x83, 0xEC, 0x28});              // sub rsp,28h  (aligned after the push)
    b.emitRip({0xFF, 0x15}, kClear);               // call [rip+ClearStaticDrawOwner]
    b.emit({0x48, 0x83, 0xC4, 0x28});              // add rsp,28h
    b.emit({0x58});                                // pop rax
    b.emit({0x48, 0x8B, 0x54, 0x33, 0x18});        // mov rdx,[rbx+rsi+18h]  (replayed)
    b.emitRip({0xFF, 0x25}, kBack);                // jmp [rip+return+5]
    const std::uintptr_t slots[kSlots] = {
        reinterpret_cast<std::uintptr_t>(&SetShadowCasterOwner),
        reinterpret_cast<std::uintptr_t>(&ClearStaticDrawOwner),
        g_executableBase + kSteamShadowDrawRva,
        reinterpret_cast<std::uintptr_t>(ret) + sizeof(returnBytes),
    };
    unsigned char* stub = b.Commit(reinterpret_cast<std::uintptr_t>(site), slots, kSlots);
    if (stub == nullptr) {
        Log("Shadow owner hook (%s) not installed: no stub memory near the site.", name);
        return false;
    }
    if (!PatchJumpRel32(ret, sizeof(returnBytes), stub + clearStub)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        Log("Shadow owner hook (%s) not installed: return site patch failed.", name);
        return false;
    }
    if (!PatchCallRel32(site, stub + setStub)) {
        Log("Shadow owner hook (%s): call patch failed; return site stays hooked (clears only).", name);
        return false;
    }
    Log("Installed the shadow owner hook (%s) at RVA 0x%llX.", name,
        static_cast<unsigned long long>(siteRva));
    return true;
}

// Static shadow recorder: site = call [rax+0A0h], return = cmp byte [rip+x],0.
bool InstallShadowStaticSite(const char* name, std::uintptr_t siteRva, std::uint32_t pass) {
    auto* site = reinterpret_cast<unsigned char*>(g_executableBase + siteRva);
    auto* ret = site + 6;
    const unsigned char before[7] = {0x48, 0x8B, 0x55, 0x08, 0x8B, 0x52, 0x40};
    const unsigned char siteBytes[6] = {0xFF, 0x90, 0xA0, 0x00, 0x00, 0x00};
    std::int32_t disp = 0;
    memcpy(&disp, ret + 2, sizeof(disp));
    const std::uintptr_t cmpTarget = reinterpret_cast<std::uintptr_t>(ret) + 7 + disp;
    if (memcmp(site - sizeof(before), before, sizeof(before)) != 0 ||
        memcmp(site, siteBytes, sizeof(siteBytes)) != 0 || ret[0] != 0x80 || ret[1] != 0x3D ||
        ret[6] != 0x00 || ret[7] != 0x74 || cmpTarget != g_executableBase + 0x32D4EEA) {
        Log("Shadow owner hook (%s) not installed: bytes do not match this build.", name);
        return false;
    }
    enum : std::size_t { kSet, kClear, kReturn, kBack, kSlots };
    StubBuilder b;
    // Set stub, entered by jmp (rsp aligned, draw args live in
    // rax/rcx/rdx/r8/r9 and [rsp+20h]/[rsp+28h]).
    const std::size_t setStub = b.code.size();
    b.emit({0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51});  // push rax, rcx, rdx, r8, r9
    b.emit({0x48, 0x83, 0xEC, 0x28});                    // sub rsp,28h  (aligned)
    b.emit({0x48, 0x89, 0xE9});                          // mov rcx,rbp
    b.emit({0x48, 0x8B, 0x55, 0x60});                    // mov rdx,[rbp+60h]  (batch cursor; r12
                                                         // holds the IA arrays at the draw)
    b.emit({0x4D, 0x89, 0xE8});                          // mov r8,r13   (static world model)
    b.emit({0x41, 0xB9});                                // mov r9d,pass
    b.emitImm32(pass);
    b.emitRip({0xFF, 0x15}, kSet);                       // call [rip+SetShadowStaticOwner]
    b.emit({0x48, 0x83, 0xC4, 0x28});                    // add rsp,28h
    b.emit({0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58});  // pop r9, r8, rdx, rcx, rax
    b.emitRip({0xFF, 0x35}, kReturn);                    // push [rip+return]
    b.emit({0xFF, 0xA0, 0xA0, 0x00, 0x00, 0x00});        // jmp [rax+0A0h]
    // Clear stub at the return site (rsp aligned; volatile registers dead
    // after the void draw), then the replayed cmp; the je follows in the exe.
    const std::size_t clearStub = b.code.size();
    b.emit({0x48, 0x83, 0xEC, 0x20});                    // sub rsp,20h
    b.emitRip({0xFF, 0x15}, kClear);                     // call [rip+ClearStaticDrawOwner]
    b.emit({0x48, 0x83, 0xC4, 0x20});                    // add rsp,20h
    b.emit({0x49, 0xBB});                                // mov r11,imm64 (cmp target)
    b.emitImm64(cmpTarget);
    b.emit({0x41, 0x80, 0x3B, 0x00});                    // cmp byte [r11],0
    b.emitRip({0xFF, 0x25}, kBack);                      // jmp [rip+return+7]
    const std::uintptr_t slots[kSlots] = {
        reinterpret_cast<std::uintptr_t>(&SetShadowStaticOwner),
        reinterpret_cast<std::uintptr_t>(&ClearStaticDrawOwner),
        reinterpret_cast<std::uintptr_t>(ret),
        reinterpret_cast<std::uintptr_t>(ret) + 7,
    };
    unsigned char* stub = b.Commit(reinterpret_cast<std::uintptr_t>(site), slots, kSlots);
    if (stub == nullptr) {
        Log("Shadow owner hook (%s) not installed: no stub memory near the site.", name);
        return false;
    }
    if (!PatchJumpRel32(ret, 7, stub + clearStub)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        Log("Shadow owner hook (%s) not installed: return site patch failed.", name);
        return false;
    }
    if (!PatchJumpRel32(site, sizeof(siteBytes), stub + setStub)) {
        Log("Shadow owner hook (%s): site patch failed; return site stays hooked (clears only).", name);
        return false;
    }
    Log("Installed the shadow owner hook (%s) at RVA 0x%llX.", name,
        static_cast<unsigned long long>(siteRva));
    return true;
}

void InstallShadowOwnerHooks() {
    if (g_layout != &kSteamLayout) {
        return;
    }
    if (!InstallInlineHook(kSteamShadowJobRva, kSteamShadowJobBytes, sizeof(kSteamShadowJobBytes),
                           reinterpret_cast<const void*>(&HookShadowJob),
                           reinterpret_cast<void**>(&g_originalShadowJob), "shadow job")) {
        return;  // no view identity without it
    }
    InstallShadowCasterSite("dynamic casters 0x328C60", 0x329079);
    InstallShadowCasterSite("dynamic casters 0x329120", 0x3294B7);
    InstallShadowStaticSite("static sun 0x2A3C70", 0x2A4779, 3);
    InstallShadowStaticSite("static local 0x2A3080", 0x2A3B99, 4);
    InstallShadowStaticSite("static local 0x2A2490", 0x2A2FA9, 5);
    InstallShadowStaticSite("static local 0x2A4850", 0x2A5369, 6);
}

// ---------------------------------------------------------------------------
// Current render pass (re-corpus notes/render-pass-tasks.md). The
// ARK_RENDERPASS task functions are registered in 0x34FE00 and called by the
// job runner (0x2C5D50/0x2C5F60, call [job+0D8h]) with rcx = job; they
// record the pass synchronously on the calling thread into the job's
// deferred context. view = [job+0x70] (the viewDef 0x3586A0 sees). A C++
// wrapper per task sets a thread-local pass for the call.
// ---------------------------------------------------------------------------
struct D2RWPass {
    std::uint32_t version;      // 1
    std::uint32_t passId;       // 1 SSAO, 2 SCREENSHADOWS, 3 RENDER_WATER
    std::uint64_t viewSerial;   // main-view serial of [job+0x70], 0 if not a main view
    const void* view;           // [job+0x70]
    std::uint32_t flushSerial;  // newest flush serial when the pass started (as in D2RWDrawOwner)
    std::uint32_t reserved;
};
static_assert(sizeof(D2RWPass) == 32, "D2RWPass layout");
thread_local D2RWPass t_pass{};
thread_local bool t_passSet = false;
std::atomic<std::uint64_t> g_passCalls[4]{};

using PassTaskFn = std::uint64_t(__fastcall*)(void*);
PassTaskFn g_originalPassTask[4] = {};

template <std::uint32_t PassId>
std::uint64_t __fastcall HookPassTask(void* job) {
    D2RWPass pass{};
    pass.version = 1;
    pass.passId = PassId;
    pass.flushSerial = g_drawSerial.load(std::memory_order_relaxed);
    __try {
        pass.view = ReadAt<const void*>(static_cast<const unsigned char*>(job), 0x70);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        pass.view = nullptr;
    }
    std::uint32_t serial = 0;
    if (pass.view != nullptr && MainViewSerial(pass.view, serial)) {
        pass.viewSerial = serial;
    }
    t_pass = pass;
    t_passSet = true;
    g_passCalls[PassId].fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t result = g_originalPassTask[PassId](job);
    t_passSet = false;
    return result;
}

// Like InstallInlineHook, but the entry gets a 5-byte jmp rel32 to a near
// relay (absolute jmp to the hook), so only `length` >= 5 bytes (whole
// prologue instructions) are replayed in the trampoline.
bool InstallInlineHookNear(std::uintptr_t rva, const unsigned char* expected, std::size_t length,
                           const void* hook, void** original, const char* description) {
    auto* entry = reinterpret_cast<unsigned char*>(g_executableBase + rva);
    if (length < 5 || length > kMaximumHookLength || memcmp(entry, expected, length) != 0) {
        Log("%s hook bytes do not match; not installed.", description);
        return false;
    }
    unsigned char* trampoline = AllocateHookTrampoline();
    auto* relay = static_cast<unsigned char*>(AllocateRelayNear(reinterpret_cast<std::uintptr_t>(entry)));
    if (trampoline == nullptr || relay == nullptr) {
        Log("%s hook not installed: no trampoline or relay memory.", description);
        return false;
    }
    memcpy(trampoline, entry, length);
    WriteAbsoluteIndirectJump(trampoline + length, entry + length);
    FlushInstructionCache(GetCurrentProcess(), trampoline, length + kAbsoluteJumpLength);
    WriteAbsoluteIndirectJump(relay, hook);
    FlushInstructionCache(GetCurrentProcess(), relay, kAbsoluteJumpLength);
    RegisterTrampolineUnwind(trampoline, entry, description);
    *original = trampoline;
    if (!PatchJumpRel32(entry, length, relay)) {
        Log("%s hook not installed: entry patch failed.", description);
        return false;
    }
    Log("Installed the %s hook at RVA 0x%llX.", description, static_cast<unsigned long long>(rva));
    return true;
}

void InstallPassTaskHooks() {
    if (g_layout != &kSteamLayout) {
        return;
    }
    // SSAO 0x305BE0: push rbx; push rsi; sub rsp,68h (7 bytes; a rel32 call follows at +10).
    static const unsigned char ssao[7] = {0x40, 0x53, 0x56, 0x48, 0x83, 0xEC, 0x68};
    InstallInlineHookNear(0x305BE0, ssao, sizeof(ssao), reinterpret_cast<const void*>(&HookPassTask<1>),
                          reinterpret_cast<void**>(&g_originalPassTask[1]), "SSAO pass");
    // SCREENSHADOWS 0x32C7F0: mov rax,rsp; 5 pushes; lea rbp,[rax-1B8h] (19 bytes).
    static const unsigned char screenShadows[19] = {0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41,
                                                    0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D,
                                                    0xA8, 0x48, 0xFE, 0xFF, 0xFF};
    InstallInlineHook(0x32C7F0, screenShadows, sizeof(screenShadows),
                      reinterpret_cast<const void*>(&HookPassTask<2>),
                      reinterpret_cast<void**>(&g_originalPassTask[2]), "SCREENSHADOWS pass");
    // RENDER_WATER 0x3045A0: push rbx; push rbp; push rdi; sub rsp,110h; mov rdi,rcx (14 bytes).
    static const unsigned char water[14] = {0x40, 0x53, 0x55, 0x57, 0x48, 0x81, 0xEC,
                                            0x10, 0x01, 0x00, 0x00, 0x48, 0x8B, 0xF9};
    InstallInlineHook(0x3045A0, water, sizeof(water), reinterpret_cast<const void*>(&HookPassTask<3>),
                      reinterpret_cast<void**>(&g_originalPassTask[3]), "RENDER_WATER pass");
}

const char* ParmName(std::uint32_t index) {
    const auto* declTable = ReadAt<const unsigned char*>(
        reinterpret_cast<const unsigned char*>(g_executableBase), 0x32F3538);
    if (declTable == nullptr || index >= 0xC27) {
        return nullptr;
    }
    const auto* decl = ReadAt<const unsigned char*>(declTable, 0xC290 + 8 * static_cast<std::size_t>(index));
    const char* name = decl != nullptr ? ReadAt<const char*>(decl, 0x8) : nullptr;
    return reinterpret_cast<std::uintptr_t>(name) > 0x10000 ? name : nullptr;
}

// Logs a parameter block's names and first four floats, in short lines.
void LogParmBlock(const char* label, const std::uint16_t* indices, const float* values,
                  std::uint32_t count) {
    std::string line;
    for (std::uint32_t k = 0; k < count; ++k) {
        const char* name = ParmName(indices[k]);
        char item[160];
        snprintf(item, sizeof(item), "%s[%u]=(%.3g %.3g %.3g %.3g) ", name != nullptr ? name : "?",
                 indices[k], values[k * 4 + 0], values[k * 4 + 1], values[k * 4 + 2],
                 values[k * 4 + 3]);
        line += item;
        if (line.size() > 600) {
            Log("RenderWorldExport %s: %s", label, line.c_str());
            line.clear();
        }
    }
    if (!line.empty()) {
        Log("RenderWorldExport %s: %s", label, line.c_str());
    }
}

// Export log: the main view's parameters, and (once per level) its
// environment block's names.
void LogViewParms() {
    D2RWViewParms copy;
    const std::uint32_t before = g_viewParms.sequence;
    memcpy(&copy, &g_viewParms, sizeof(copy));  // main thread: no writer now
    Log("RenderWorldExport view: setups %llu (at most %llu per flush), viewID %d, flush serial "
        "%llu of %llu, staticTimeScale %u, absTime %.4f %.4f %.4f %.4f %.4f, delta %.5f %.5f "
        "%.5f %.5f %.5f, env %u, sequence %u.",
        static_cast<unsigned long long>(g_viewSetups),
        static_cast<unsigned long long>(g_viewSetupsPerFlushMax), copy.viewId,
        static_cast<unsigned long long>(copy.flushSerial),
        static_cast<unsigned long long>(g_viewFlushSerial), copy.staticTimeScale, copy.absTime[0],
        copy.absTime[1], copy.absTime[2], copy.absTime[3], copy.absTime[4], copy.deltaTime[0],
        copy.deltaTime[1], copy.deltaTime[2], copy.deltaTime[3], copy.deltaTime[4],
        copy.envCount, before);
    g_viewSetupsPerFlushMax = 0;
    static bool namesLogged = false;
    if (!namesLogged && ParmName(972) != nullptr) {
        namesLogged = true;
        std::string line;
        for (std::uint32_t index = 960; index < 992; ++index) {
            const char* name = ParmName(index);
            line += std::to_string(index) + "=" + (name != nullptr ? name : "?") + " ";
        }
        Log("RenderWorldExport parameter names 960-991: %s", line.c_str());
    }
    static std::uint32_t loggedCount = 0;
    static std::uint16_t loggedFirst = 0;
    if (copy.envCount == 0 || (copy.envCount == loggedCount && copy.envIndex[0] == loggedFirst)) {
        return;
    }
    loggedCount = copy.envCount;
    loggedFirst = copy.envIndex[0];
    LogParmBlock("env parms", copy.envIndex, &copy.envValue[0][0], copy.envCount);
    Log("RenderWorldExport env parms: %u in the block.", copy.envCount);
}


std::atomic<bool> g_renderWorldExportRequested{false};
D2RWSnapshot g_rwSnapshot{};
std::vector<D2RWModel> g_rwModels;
// Appended when a model is added (or its surface list changes); a model's
// old slice stays unused until the level changes and everything restarts.
std::vector<D2RWSurface> g_rwSurfaces;
std::vector<D2RWStream> g_rwStreams;
// Per handle: what the surface list looked like when last read. Skinned
// models rebuild the list in place for the current LOD and visible body parts
// (0x25ED30, 0x25E4D0), so the data pointer alone does not show a change.
struct RwSurfaceSignature {
    const void* data = nullptr;
    std::uint32_t count = 0;
    std::int32_t lod = 0;
    std::uint64_t contents = 0;  // skinned: hash of geometry, ranges, joint offsets
    bool operator==(const RwSurfaceSignature& other) const {
        return data == other.data && count == other.count && lod == other.lod &&
               contents == other.contents;
    }
};
std::vector<RwSurfaceSignature> g_rwSurfaceListSeen;
std::vector<std::uint32_t> g_rwGeometryChanged;
std::uint64_t g_rwSurfaceRereads = 0;
std::uint64_t g_rwCompactions = 0;
std::vector<std::uint32_t> g_rwSkinnedHandles;
std::vector<std::uint32_t> g_rwAdded;
std::vector<std::uint32_t> g_rwRemoved;
std::vector<std::uint32_t> g_rwMoved;
// Per handle: the pointer last seen in the slot (eligible or not), so slots
// that did not change are never read again.
std::vector<void*> g_rwSlotPointer;
void* g_rwWorld = nullptr;
// Handles of extra-class models: their MarkDirty is not hooked, so their
// matrix is compared every build.
std::vector<std::uint32_t> g_rwPolled;
struct RenderWorldExportStats {
    std::uint64_t builds = 0;
    std::uint64_t added = 0;
    std::uint64_t removed = 0;
    std::uint64_t moved = 0;
    std::uint64_t ticks = 0;
    std::uint64_t lastLog = 0;
    std::uint64_t lodChanges = 0;
    // Build phases: slot diff, moves, skinned, rigid, publish, static world.
    std::array<std::uint64_t, 9> phaseTicks{};  // [6..8]: skinned walk, palette prep, parallel eval
    std::uint64_t rigidVisited = 0;
};
RenderWorldExportStats g_rwStats;
std::uint64_t g_rwSerial = 0;
bool g_rwHasSerial = false;

void* ReadGameRenderWorld() {
    auto* game = *reinterpret_cast<unsigned char**>(g_executableBase + g_layout->gamePointerRva);
    if (game == nullptr || *reinterpret_cast<std::uintptr_t*>(game) !=
                               g_executableBase + g_layout->gameVtable.rva) {
        return nullptr;
    }
    void* world = nullptr;
    memcpy(&world, game + 0x1E8940, sizeof(world));
    return world;
}

// Per-model shader time, read where the build already touches the model
// (same cache line as the surface list at +0x1C00); a separate pass over every
// model cost ~1 ms on large maps.
std::vector<D2RWModelTime> g_rwModelTimes;
void NoteModelTime(std::uint32_t handle, const unsigned char* bytes) {
    if (handle >= g_rwModelTimes.size()) {
        g_rwModelTimes.resize(static_cast<std::size_t>(handle) + 1);
    }
    D2RWModelTime& time = g_rwModelTimes[handle];
    time.timeOffset = ReadAt<float>(bytes, 0x1C2C);
    time.timeScale = static_cast<std::uint8_t>((bytes[0x1C31] >> 4) & 7);
}
std::vector<D2RWModelDraw> g_rwModelDraw;
void NoteModelDraw(std::uint32_t handle, const unsigned char* bytes) {
    if (handle >= g_rwModelDraw.size()) {
        g_rwModelDraw.resize(static_cast<std::size_t>(handle) + 1);
    }
    D2RWModelDraw& draw = g_rwModelDraw[handle];
    draw.drawFlags = bytes[0x18BC];
    draw.drawFlags2 = bytes[0x18BD];
    draw.projScale = ReadAt<float>(bytes, 0x18B4);
    memcpy(draw.origin, bytes + 0x1860, sizeof(draw.origin));
}
// Skinned palettes (extension bit 2). Flush thread only, except the
// checksums, which the upload hook compares against (render jobs run after
// the flush and finish before the next one).
std::vector<D2RWSkinPalette> g_rwSkinPalettes;
std::vector<std::uint32_t> g_rwPaletteHandlesLast;
// Per handle, the palette the GPU joint buffer holds after this frame's
// upload. The upload (0x25F930) only sends a new pose while pending (+0x1FB1)
// > 0, or when FPS-fix forces an interpolated one, so a model with pending <= 0
// that was not interpolating keeps last frame's rows: no work for it.
struct RwPaletteSlot {
    const void* model = nullptr;
    const void* cpu = nullptr;
    std::uint32_t jointCount = 0;
    std::uint32_t padded = 0;
    std::uint8_t state = 0;  // 0 empty, 1 interpolated, 2 CPU pose, 3 held (interpolated pose the engine keeps)
    std::uint32_t hookFrame = 0;  // frameIndex + 1 of the last upload-hook call (0: never)
    std::vector<d2_pose::JointMatrix> rows;
    // Models the upload hook does not see (not drawn): their own tick
    // history, interpolated like PrepareSkeletalPose does (same alpha, same
    // rigidity and continuity checks) but without its shared track table, so
    // these run in parallel.
    std::vector<d2_pose::JointMatrix> histPrev;
    std::vector<d2_pose::JointMatrix> histCur;
    double histPrevTime = 0.0;
    double histCurTime = 0.0;
    bool histValid = false;
    bool histPair = false;
    bool worldModel = false;  // depth hack 0: WorldSkeletons applies
    // Build-time palette for this frame (D2RW_ReadSkinPalette): evaluated at
    // the flush for every skinned model from its own history, never written
    // by the upload hook.
    std::vector<d2_pose::JointMatrix> buildRows;
    std::uint32_t buildFrame = 0xFFFFFFFFu;
    std::uint8_t buildSource = 0;
};
std::vector<RwPaletteSlot> g_rwPaletteSlots;
// Held exclusive by the flush while it (re)sizes slots and evaluates the
// build-time palettes; shared by D2RW_ReadSkinPalette.
SRWLOCK g_buildPaletteLock = SRWLOCK_INIT;
std::uint32_t g_buildPaletteFrame = 0xFFFFFFFFu;  // frameIndex of the complete build-time set
std::uint64_t g_rwPaletteEvaluated = 0;
std::uint64_t g_rwPaletteBuildEvaluated = 0;  // build-time only (drawn-last-frame models)
std::uint64_t g_rwPaletteHooked = 0;
std::unique_ptr<std::atomic<std::uint64_t>[]> g_rwPaletteChecksums;  // per handle
std::atomic<std::uint64_t> g_rwPaletteUploadMatches{0};
std::atomic<std::uint64_t> g_rwPaletteUploadMismatches{0};

bool SkeletalExportInterpolationEnabled() {
    return RuntimeSkeletalInterpolationEnabled() &&
           (g_interpolateWorldSkeletons || g_interpolateFirstPersonSkeletons ||
            g_interpolateCinematicSkeletons) &&
           g_skinnedPoseUploadTrampoline != nullptr;
}


std::vector<std::uint32_t> g_rwPaletteUndrawn;
std::vector<std::uint32_t> g_rwPaletteBuildOnly;  // left to the upload hook; build-time palette only
PresentationContext g_rwPaletteContext{};
bool g_rwPaletteContextValid = false;

// Flush thread: checks the model, sizes its slot, and either leaves it to the
// upload hook (drawn last frame; build-time palette only) or queues it as undrawn
// (both evaluated by EvaluateBuildPalette).
void BuildSkinPalette(std::uint32_t handle, void* model) {
    const auto* bytes = static_cast<const unsigned char*>(model);
    const std::uint32_t jointCount = ReadAt<std::uint32_t>(bytes, kSkinnedTrueJointCountOffset);
    const std::uint32_t padded =
        ReadAt<std::uint32_t>(bytes, kSkinnedPosePaddedCountOffset) & 0x00FFFFFFU;
    const auto* cpu = ReadAt<const d2_pose::JointMatrix*>(bytes, kSkinnedPoseCpuListOffset);
    if (handle >= g_rwPaletteSlots.size()) {
        g_rwPaletteSlots.resize(static_cast<std::size_t>(handle) + 1);
    }
    RwPaletteSlot& slot = g_rwPaletteSlots[handle];
    if (cpu == nullptr || jointCount == 0 || jointCount > kMaximumJointCount ||
        padded != ((jointCount + 7U) & ~7U) || padded > kMaximumJointCount) {
        slot.state = 0;
        return;
    }
    const bool sameModel = slot.state != 0 && slot.model == model && slot.cpu == cpu &&
                           slot.jointCount == jointCount && slot.padded == padded;
    D2RWSkinPalette& out = g_rwSkinPalettes[handle];
    out.jointCount = jointCount;
    out.paddedJointCount = padded;
    if (sameModel && slot.hookFrame == g_rwSnapshot.frameIndex) {
        // The upload hook ran for it last frame (frameIndex - 1 + 1): it will
        // most likely run again in this frame's render jobs and write the slot
        // there, in parallel. Until it does, frameIndex says last frame.
        ++g_rwPaletteHooked;
        out.rows = slot.rows[0].values;
        out.frameIndex = g_rwSnapshot.frameIndex - 1;
        out.source = slot.state == 2 ? 2 : 1;
        g_rwPaletteBuildOnly.push_back(handle);
        return;
    }
    if (!sameModel) {
        slot = RwPaletteSlot{};
        slot.model = model;
        slot.cpu = cpu;
        slot.jointCount = jointCount;
        slot.padded = padded;
        slot.state = 2;
    }
    if (slot.rows.size() != padded) {
        slot.rows.resize(padded);
    }
    float depthHack = 0.0f;
    memcpy(&depthHack, bytes + kRenderModelDepthHackOffset, sizeof(depthHack));
    slot.worldModel = std::isfinite(depthHack) && std::abs(depthHack) <= 1.0e-6f;
    out.rows = slot.rows[0].values;
    out.frameIndex = g_rwSnapshot.frameIndex;
    g_rwPaletteUndrawn.push_back(handle);
}

// Any thread, one handle each (std::execution::par from the flush): this
// frame's build-time palette into buildRows; for a model the upload hook will
// not see (undrawn), it is also the exported palette (rows).
void EvaluateBuildPalette(std::uint32_t handle, bool undrawn) {
    RwPaletteSlot& slot = g_rwPaletteSlots[handle];
    const auto* cpu = static_cast<const d2_pose::JointMatrix*>(slot.cpu);
    const std::uint32_t joints = slot.jointCount;
    const std::size_t padded = slot.padded;
    if (slot.buildRows.size() != padded) {
        slot.buildRows.resize(padded);
    }
    bool interpolated = false;
    if (g_rwPaletteContextValid && slot.worldModel && g_interpolateWorldSkeletons &&
        RuntimeSkeletalInterpolationEnabled()) {
        const PresentationContext& context = g_rwPaletteContext;
        if (!slot.histValid || slot.histCur.size() != padded) {
            slot.histCur.assign(cpu, cpu + padded);
            slot.histPrev.assign(cpu, cpu + padded);
            slot.histCurTime = context.simulationTime;
            slot.histPrevTime = context.simulationTime;
            slot.histValid = true;
            slot.histPair = false;
        } else if (context.simulationTime > slot.histCurTime + kTimeEpsilon) {
            const double interval = context.simulationTime - slot.histCurTime;
            const bool changed =
                memcmp(slot.histCur.data(), cpu, joints * sizeof(d2_pose::JointMatrix)) != 0;
            bool rigid = changed;  // only a changed pose can start a pair
            for (std::uint32_t index = 0; rigid && index < joints; ++index) {
                rigid = d2_pose::IsRigid(cpu[index]);
            }
            if (changed && rigid && interval > kTimeEpsilon &&
                interval <= kMaximumSkeletalStateInterval * context.intervalScale &&
                JointPalettesAreContinuous(slot.histCur.data(), cpu, joints)) {
                slot.histPrev.swap(slot.histCur);
                slot.histCur.assign(cpu, cpu + padded);
                slot.histPair = true;
            } else {
                slot.histCur.assign(cpu, cpu + padded);
                slot.histPair = false;
            }
            slot.histPrevTime = slot.histCurTime;
            slot.histCurTime = context.simulationTime;
        } else if (context.simulationTime < slot.histCurTime - kTimeEpsilon) {
            slot.histValid = false;  // time went back (load): restart next frame
            slot.histPair = false;
        }
        const double pairInterval = slot.histCurTime - slot.histPrevTime;
        if (slot.histPair && pairInterval > kTimeEpsilon) {
            const double alpha =
                Clamp((context.scaledTime - slot.histPrevTime) / pairInterval, kMinimumAlpha,
                      kMaximumAlpha);
            interpolated = d2_pose::InterpolateJointPalettes(
                slot.histPrev.data(), slot.histCur.data(), joints, alpha, slot.buildRows.data(),
                false);
            if (!interpolated) {
                slot.histPair = false;
            }
        }
    }
    // Interpolation wrote joints [0, joints); the padding (and every row when
    // not interpolating) is the CPU pose, as the upload would send it.
    const std::size_t fromCpu = interpolated ? joints : 0;
    if (padded > fromCpu) {
        memcpy(slot.buildRows.data() + fromCpu, cpu + fromCpu,
               (padded - fromCpu) * sizeof(d2_pose::JointMatrix));
    }
    slot.buildFrame = g_rwSnapshot.frameIndex;
    slot.buildSource = interpolated ? 1 : 2;
    if (undrawn) {
        memcpy(slot.rows.data(), slot.buildRows.data(), padded * sizeof(d2_pose::JointMatrix));
        slot.state = interpolated ? 1 : 2;
        g_rwSkinPalettes[handle].source = interpolated ? 1 : 2;
    }
}

// Render jobs, after this frame's flush: the palette the upload hook just
// sent (or, with no upload, the one the GPU keeps) goes into the model's slot.
// Slots are sized at the flush, so this never reallocates; each handle is
// written by one job.
void NoteUploadedPalette(const void* renderModel, const void* rows, bool uploaded,
                         bool interpolated) {
    if (renderModel == nullptr || rows == nullptr || g_rwPaletteSlots.empty()) {
        return;
    }
    std::uint16_t handle = 0;
    memcpy(&handle, static_cast<const unsigned char*>(renderModel) + kRenderModelHandleOffset,
           sizeof(handle));
    if (handle >= g_rwPaletteSlots.size() || handle >= g_rwSkinPalettes.size()) {
        return;
    }
    RwPaletteSlot& slot = g_rwPaletteSlots[handle];
    if (slot.state == 0 || slot.model != renderModel || slot.rows.size() != slot.padded) {
        return;
    }
    if (uploaded) {
        memcpy(slot.rows.data(), rows, slot.padded * sizeof(d2_pose::JointMatrix));
        slot.state = interpolated ? 1 : 2;
    }
    const std::uint32_t frame = g_rwSnapshot.frameIndex;
    slot.hookFrame = frame + 1;
    D2RWSkinPalette& out = g_rwSkinPalettes[handle];
    out.frameIndex = frame;
    out.source = slot.state == 2 ? 2 : 1;
}

// Upload hook: does the palette it just sent equal the one exported at the
// flush? Counts only; logged with the export stats.
void CompareUploadWithExport(const void* renderModel, std::uint64_t outputChecksum) {
    if (!g_rwPaletteChecksums || renderModel == nullptr) {
        return;
    }
    std::uint16_t handle = 0;
    memcpy(&handle, static_cast<const unsigned char*>(renderModel) + kRenderModelHandleOffset,
           sizeof(handle));
    const std::uint64_t exported = g_rwPaletteChecksums[handle].load(std::memory_order_relaxed);
    if (exported == 0) {
        return;
    }
    (exported == outputChecksum ? g_rwPaletteUploadMatches : g_rwPaletteUploadMismatches)
        .fetch_add(1, std::memory_order_relaxed);
}

void RefreshModelTimes(std::uint32_t /*handleCount*/) {
    g_rwModelTimes.resize(g_rwModels.size());
    g_rwModelDraw.resize(g_rwModels.size());
}

// Every buffer in g_rwSurfaces/g_rwStreams holds one reference, taken when
// its slice is appended and dropped when the slice is (compaction, clear), so
// any pointer in the current snapshot stays alive at least until the next
// build.
void RetainBuffer(void* buffer) {
    if (buffer != nullptr) {
        static_cast<IUnknown*>(buffer)->AddRef();
    }
}
void ReleaseBuffer(void* buffer) {
    if (buffer != nullptr) {
        static_cast<IUnknown*>(buffer)->Release();
    }
}

std::vector<std::uint32_t> g_rwSkinMarkSeen;       // per handle: g_rwMarkDirtyCount at the last build
std::vector<std::uint32_t> g_rwSkinMarkSeenPrev;   // and at the build before
std::vector<const void*> g_rwSkinWalkModel;        // per handle: model last walked
std::vector<std::uint64_t> g_rwSkinClothHash;      // per handle

void ClearRenderWorldExport() {
    g_rwModels.clear();
    g_rwSlotPointer.clear();
    g_rwAdded.clear();
    g_rwRemoved.clear();
    g_rwMoved.clear();
    g_rwPolled.clear();
    for (const D2RWSurface& surface : g_rwSurfaces) {
        ReleaseBuffer(surface.indexBuffer);
    }
    for (const D2RWStream& stream : g_rwStreams) {
        ReleaseBuffer(stream.buffer);
    }
    g_rwSurfaces.clear();
    g_rwStreams.clear();
    g_rwSurfaceListSeen.clear();
    g_rwSkinnedHandles.clear();
    g_rwGeometryChanged.clear();
    g_rwModelTimes.clear();
    g_rwModelDraw.clear();
    g_rwSkinMarkSeen.clear();
    g_rwSkinMarkSeenPrev.clear();
    g_rwSkinWalkModel.clear();
    g_rwSkinClothHash.clear();
    g_rwSkinPalettes.clear();
    g_rwPaletteSlots.clear();
}

// Flush thread: freed models' slots are marked so the next snapshot reports
// them removed even when the same address is back in the same slot.
void ForgetRenderWorldExportModels(const std::vector<void*>& freedSorted) {
    for (void*& seen : g_rwSlotPointer) {
        if (seen != nullptr && std::binary_search(freedSorted.begin(), freedSorted.end(), seen)) {
            seen = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
        }
    }
}

void BuildStaticWorldExport(void* world);
void CollectStaticWorldMaterials(std::unordered_set<const void*>& materials);
const void* StaticWorldInstanceBuffer();

// The ID3D11Buffer vtable, learned from the static world's instance buffer.
// Pointers the export publishes as buffers must match it; anything else
// (an arkBuffer, a view, garbage read mid-rebuild) is published as null.
std::uint64_t g_rwBuffersRejected = 0;
bool IsD3D11Buffer(const void* object) {
    const void* reference = StaticWorldInstanceBuffer();
    if (object == nullptr || reference == nullptr) {
        return object != nullptr;  // nothing to compare against yet
    }
    return *static_cast<void* const*>(object) == *static_cast<void* const*>(reference);
}
void* CheckedBuffer(void* object) {
    if (object != nullptr && !IsD3D11Buffer(object)) {
        ++g_rwBuffersRejected;
        return nullptr;
    }
    return object;
}


// --- per-model geometry (version 3; layouts: render-world-coverage.md pass 10)
std::uint32_t ReadMaterialFlags(const unsigned char* material) {
    return material != nullptr ? ReadAt<std::uint32_t>(material, 0x48) : 0;
}
const char* ReadMaterialName(const unsigned char* material) {
    return material != nullptr ? ReadAt<const char*>(material, 0x8) : nullptr;
}
// A 0x20-byte buffer view: +0 arkBuffer* (its +0 is the ID3D11Buffer*),
// +0x10 byte offset, +0x18 stride (u32 reads of size_t fields).
void* ReadViewBuffer(const unsigned char* view) {
    const auto* buffer = view != nullptr ? ReadAt<const unsigned char*>(view, 0) : nullptr;
    return buffer != nullptr ? ReadAt<void*>(buffer, 0) : nullptr;
}

// Appends one surface: geometry is an idTriangles* (or cloth triangles, same
// layout); numIndices 0 means the whole geometry.
void AppendSurface(D2RWModel& entry, const unsigned char* material, const unsigned char* geometry,
                   std::uint32_t jointOffset, std::uint32_t firstIndex, std::uint32_t numIndices) {
    const auto* topologies = reinterpret_cast<const std::uint32_t*>(g_executableBase + 0x1B14D08);
    D2RWSurface out{};
    out.material = material;
    out.materialName = ReadMaterialName(material);
    out.materialFlags = ReadMaterialFlags(material);
    out.vertexCount = ReadAt<std::uint32_t>(geometry, 0x38);
    const std::uint32_t topologyIndex = ReadAt<std::uint32_t>(geometry, 0x98);
    out.topology = topologyIndex < 5 ? topologies[topologyIndex] : 0;
    const auto* decl = ReadAt<const unsigned char*>(geometry, 0x90);
    const std::uint16_t declId = decl != nullptr ? ReadAt<std::uint16_t>(decl, 0x12) : 0xFFFF;
    out.declId = declId < std::size(kD2VertexDecls) ? declId : 0xFFFFFFFFu;
    out.jointOffset = jointOffset;
    const auto* indexView = ReadAt<const unsigned char*>(geometry, 0x298);
    if (indexView != nullptr) {
        const bool wide = geometry[0x9C] == 4;
        const std::uint32_t indexSize = wide ? 4 : 2;
        out.indexBuffer = CheckedBuffer(ReadViewBuffer(indexView));
        RetainBuffer(out.indexBuffer);
        out.indexFormat = wide ? 42u : 57u;
        out.startIndex = ReadAt<std::uint32_t>(indexView, 0x10) / indexSize + firstIndex;
        out.indexCount = numIndices != 0 ? numIndices : ReadAt<std::uint32_t>(geometry, 0x34);
    }
    const auto* views = ReadAt<const unsigned char*>(geometry, 0xA0);
    const std::uint32_t streams = views != nullptr ? geometry[0xA8] : 0;
    out.firstStream = static_cast<std::uint32_t>(g_rwStreams.size());
    out.streamCount = streams;
    for (std::uint32_t stream = 0; stream < streams; ++stream) {
        const unsigned char* view = views + static_cast<std::size_t>(stream) * 0x20;
        g_rwStreams.push_back({CheckedBuffer(ReadViewBuffer(view)), ReadAt<std::uint32_t>(view, 0x10),
                               ReadAt<std::uint32_t>(view, 0x18)});
        RetainBuffer(g_rwStreams.back().buffer);
    }
    g_rwSurfaces.push_back(out);
    ++entry.surfaceCount;
}

// Static and other models: the surface list at +0x1C00 as the engine holds it.
const void* AppendModelSurfaces(D2RWModel& entry, const unsigned char* model) {
    entry.firstSurface = static_cast<std::uint32_t>(g_rwSurfaces.size());
    entry.surfaceCount = 0;
    const auto* list = ReadAt<const unsigned char*>(model, 0x1C00);
    if (list == nullptr) {
        return nullptr;
    }
    const auto* surfaces = ReadAt<const unsigned char*>(list, 0);
    const std::uint32_t count = ReadAt<std::uint32_t>(list, 8) & 0xFFFFFF;
    if (surfaces == nullptr) {
        return nullptr;
    }
    for (std::uint32_t index = 0; index < count; ++index) {
        const unsigned char* surface = surfaces + static_cast<std::size_t>(index) * 0x80;
        const auto* geometry = ReadAt<const unsigned char*>(surface, 0x30);
        if (geometry == nullptr) {
            continue;
        }
        AppendSurface(entry, ReadAt<const unsigned char*>(surface, 0x0), geometry,
                      ReadAt<std::uint32_t>(surface, 0x58), ReadAt<std::uint32_t>(surface, 0x5C),
                      ReadAt<std::uint32_t>(surface, 0x60));
    }
    return surfaces;
}

// Skinned models: the engine fills +0x1C00 only when a model is drawn
// (0x25E4D0), so walk the visible meshes the way 0x25ED30 and 0x25E4D0 do.
// Visible meshes: [model+0x1C40+8i], i < [model+0x1F40] (current LOD, masks
// applied). Each mesh's body parts ([mesh+0xA8] {id, start, count}, count
// [mesh+0xB0]) are kept when bit id of [model+0x1FF0] is set; a run of kept
// parts becomes one surface. Material: skin remap [[model+0x18A0]+8i], else
// mesh+0x28. Geometry mesh+0x90 and joint offset mesh+0x5C, unless the
// mesh's running number n has cloth ([model+0x1F50+16*lod][n]): then the
// cloth triangles (already skinned, decl 10) with joint offset 0.
//
// The render thread rebuilds these lists while the flush thread reads them,
// so every read, geometry included, happens under SEH into plain data; a
// fault drops the model's surfaces for that read and is counted.
constexpr std::uint32_t kSkinnedMaxSurfaces = 128;
constexpr std::uint32_t kSkinnedMaxStreams = 8;
struct SkinnedSurfaceRead {
    const unsigned char* material;
    const char* materialName;
    std::uint32_t materialFlags;
    const unsigned char* geometry;
    bool cloth;
    std::uint32_t cpuDeclId;  // idTriangles+0x70 decl id (diagnostics)
    std::uint32_t jointOffset;
    std::uint32_t firstIndex;
    std::uint32_t numIndices;
    std::uint32_t vertexCount;
    std::uint32_t topologyIndex;
    std::uint32_t declId;
    void* indexBuffer;
    std::uint32_t indexByteOffset;
    std::uint32_t wholeIndexCount;
    bool hasIndexView;
    bool wideIndices;
    std::uint32_t streamCount;
    D2RWStream streams[kSkinnedMaxStreams];
};
struct SkinnedRead {
    std::uint32_t count;
    bool truncated;
    SkinnedSurfaceRead surfaces[kSkinnedMaxSurfaces];
};
SkinnedRead g_skinnedRead;  // flush thread only
std::uint64_t g_rwSkinnedReadFaults = 0;
bool g_skinnedReadFaulted = false;

void ReadSkinnedGeometry(SkinnedSurfaceRead& out) {
    const unsigned char* geometry = out.geometry;
    out.materialName = ReadMaterialName(out.material);
    out.materialFlags = ReadMaterialFlags(out.material);
    out.vertexCount = ReadAt<std::uint32_t>(geometry, 0x38);
    out.topologyIndex = ReadAt<std::uint32_t>(geometry, 0x98);
    const auto* decl = ReadAt<const unsigned char*>(geometry, 0x90);
    out.declId = decl != nullptr ? ReadAt<std::uint16_t>(decl, 0x12) : 0xFFFFu;
    const auto* cpuDecl = ReadAt<const unsigned char*>(geometry, 0x70);
    out.cpuDeclId = cpuDecl != nullptr ? ReadAt<std::uint16_t>(cpuDecl, 0x12) : 0xFFFFu;
    const auto* indexView = ReadAt<const unsigned char*>(geometry, 0x298);
    out.hasIndexView = indexView != nullptr;
    if (indexView != nullptr) {
        out.wideIndices = geometry[0x9C] == 4;
        out.indexBuffer = CheckedBuffer(ReadViewBuffer(indexView));
        out.indexByteOffset = ReadAt<std::uint32_t>(indexView, 0x10);
        out.wholeIndexCount = ReadAt<std::uint32_t>(geometry, 0x34);
    }
    const auto* views = ReadAt<const unsigned char*>(geometry, 0xA0);
    const std::uint32_t streams = views != nullptr ? geometry[0xA8] : 0;
    out.streamCount = streams < kSkinnedMaxStreams ? streams : kSkinnedMaxStreams;
    for (std::uint32_t stream = 0; stream < out.streamCount; ++stream) {
        const unsigned char* view = views + static_cast<std::size_t>(stream) * 0x20;
        out.streams[stream] = {CheckedBuffer(ReadViewBuffer(view)), ReadAt<std::uint32_t>(view, 0x10),
                               ReadAt<std::uint32_t>(view, 0x18)};
    }
}

void EmitSkinnedSurface(SkinnedRead& read, const unsigned char* material,
                        const unsigned char* geometry, bool cloth, std::uint32_t jointOffset,
                        std::uint32_t first, std::uint32_t count) {
    if (read.count >= kSkinnedMaxSurfaces) {
        read.truncated = true;
        return;
    }
    SkinnedSurfaceRead& out = read.surfaces[read.count];
    memset(&out, 0, sizeof(out));
    out.material = material;
    out.geometry = geometry;
    out.cloth = cloth;
    out.jointOffset = cloth ? kD2RWJointNone : jointOffset;
    out.firstIndex = first;
    out.numIndices = count;
    ReadSkinnedGeometry(out);
    ++read.count;
}

void WalkSkinnedSurfacesUnguarded(const unsigned char* model, SkinnedRead& read) {
    std::int32_t visible = ReadAt<std::int32_t>(model, 0x1F40);
    visible = visible < 0 ? 0 : (visible > 64 ? 64 : visible);
    const std::int32_t lod = ReadAt<std::int32_t>(model, 0x1FB8);
    const std::uint64_t bodyParts = ReadAt<std::uint64_t>(model, 0x1FF0);
    const auto* remap = ReadAt<const unsigned char* const*>(model, 0x18A0);
    const std::uint32_t remapCount = ReadAt<std::uint32_t>(model, 0x18A8) & 0xFFFFFF;
    const unsigned char* const* cloth = nullptr;
    std::uint32_t clothCount = 0;
    if (lod >= 0 && lod < 6) {
        cloth = ReadAt<const unsigned char* const*>(model, 0x1F50 + 16 * static_cast<std::size_t>(lod));
        clothCount = ReadAt<std::uint32_t>(model, 0x1F58 + 16 * static_cast<std::size_t>(lod)) & 0xFFFFFF;
    }
    for (std::int32_t i = 0; i < visible; ++i) {
        const auto* mesh = ReadAt<const unsigned char*>(model, 0x1C40 + 8 * static_cast<std::size_t>(i));
        if (mesh == nullptr) {
            continue;
        }
        const unsigned char* material = nullptr;
        if (remap != nullptr && static_cast<std::uint32_t>(i) < remapCount) {
            material = remap[i];
        }
        if (material == nullptr) {
            material = ReadAt<const unsigned char*>(mesh, 0x28);
        }
        const auto* geometry = ReadAt<const unsigned char*>(mesh, 0x90);
        std::uint32_t jointOffset = ReadAt<std::uint32_t>(mesh, 0x5C);
        bool isCloth = false;
        const std::int32_t running = ReadAt<std::int32_t>(model, 0x1E40 + 4 * static_cast<std::size_t>(i));
        if (cloth != nullptr && running >= 0 && static_cast<std::uint32_t>(running) < clothCount &&
            cloth[running] != nullptr) {
            geometry = cloth[running];
            jointOffset = 0;
            isCloth = true;
        }
        if (geometry == nullptr) {
            continue;
        }
        const auto* parts = ReadAt<const unsigned char*>(mesh, 0xA8);
        const std::uint32_t partCount = ReadAt<std::uint32_t>(mesh, 0xB0) & 0xFFFFFF;
        if (parts == nullptr || partCount == 0) {
            EmitSkinnedSurface(read, material, geometry, isCloth, jointOffset, 0, 0);
            continue;
        }
        bool inRun = false;
        std::uint32_t runStart = 0;
        std::uint32_t runCount = 0;
        for (std::uint32_t part = 0; part < partCount && part < 256; ++part) {
            const unsigned char* entry = parts + static_cast<std::size_t>(part) * 12;
            const std::uint32_t id = ReadAt<std::uint32_t>(entry, 0);
            const bool kept = id < 64 && ((bodyParts >> id) & 1) != 0;
            if (kept) {
                if (!inRun) {
                    runStart = ReadAt<std::uint32_t>(entry, 4);
                    runCount = 0;
                    inRun = true;
                }
                runCount += ReadAt<std::uint32_t>(entry, 8);
            } else if (inRun) {
                EmitSkinnedSurface(read, material, geometry, isCloth, jointOffset, runStart, runCount);
                inRun = false;
            }
        }
        if (inRun) {
            EmitSkinnedSurface(read, material, geometry, isCloth, jointOffset, runStart, runCount);
        }
    }
}

// Fills g_skinnedRead; false (and nothing read) on a fault.
bool ReadSkinnedSurfaces(const unsigned char* model) {
    g_skinnedReadFaulted = false;
    g_skinnedRead.count = 0;
    g_skinnedRead.truncated = false;
    __try {
        WalkSkinnedSurfacesUnguarded(model, g_skinnedRead);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_skinnedRead.count = 0;
        ++g_rwSkinnedReadFaults;
        g_skinnedReadFaulted = true;
        return false;
    }
    return true;
}

void AppendSkinnedSurfaces(D2RWModel& entry) {
    const auto* topologies = reinterpret_cast<const std::uint32_t*>(g_executableBase + 0x1B14D08);
    entry.firstSurface = static_cast<std::uint32_t>(g_rwSurfaces.size());
    entry.surfaceCount = 0;
    for (std::uint32_t index = 0; index < g_skinnedRead.count; ++index) {
        const SkinnedSurfaceRead& read = g_skinnedRead.surfaces[index];
        D2RWSurface out{};
        out.material = read.material;
        out.materialName = read.materialName;
        out.materialFlags = read.materialFlags;
        out.vertexCount = read.vertexCount;
        out.topology = read.topologyIndex < 5 ? topologies[read.topologyIndex] : 0;
        out.declId = read.declId < std::size(kD2VertexDecls) ? read.declId : 0xFFFFFFFFu;
        out.jointOffset = read.jointOffset;
        if (read.hasIndexView) {
            const std::uint32_t indexSize = read.wideIndices ? 4 : 2;
            out.indexBuffer = read.indexBuffer;
            RetainBuffer(out.indexBuffer);
            out.indexFormat = read.wideIndices ? 42u : 57u;
            out.startIndex = read.indexByteOffset / indexSize + read.firstIndex;
            out.indexCount = read.numIndices != 0 ? read.numIndices : read.wholeIndexCount;
        }
        out.firstStream = static_cast<std::uint32_t>(g_rwStreams.size());
        out.streamCount = read.streamCount;
        for (std::uint32_t stream = 0; stream < read.streamCount; ++stream) {
            g_rwStreams.push_back(read.streams[stream]);
            RetainBuffer(read.streams[stream].buffer);
        }
        g_rwSurfaces.push_back(out);
        ++entry.surfaceCount;
    }
}

// Skinned state that changes per frame: which joint buffer is current, LOD
// and the visible meshes (arkSkinnedRenderModel).
// Skinned surface lists change only when the model is committed (flush ->
// 0x2395A0 -> vtbl+0xC8 0x25D920 -> 0x25ED30 rebuilds +0x1C40/+0x1F40/+0x1E40
// from LOD, masks and remap), except cloth: 0x25E650 swaps a triangles
// pointer inside [model+0x1F50+16*lod] from game code with no MarkDirty
// (re-corpus notes/skinned-walk-writers.md). So the full walk runs only for
// models committed this flush or whose cloth pointers changed.
std::uint64_t g_rwSkinWalks = 0;
std::uint64_t g_rwSkinWalkSkips = 0;
std::uint64_t g_rwSkinSkipChecks = 0;      // RenderWorldExportLog: skipped models re-walked
std::uint64_t g_rwSkinSkipMismatches = 0;  // ... whose signature had changed (should stay 0)

std::uint64_t ClothPointerHashUnguarded(const unsigned char* model) {
    const std::int32_t lod = ReadAt<std::int32_t>(model, 0x1FB8);
    if (lod < 0 || lod >= 6) {
        return 0;
    }
    const auto* cloth = ReadAt<const void* const*>(model, 0x1F50 + 16 * static_cast<std::size_t>(lod));
    const std::uint32_t count =
        ReadAt<std::uint32_t>(model, 0x1F58 + 16 * static_cast<std::size_t>(lod)) & 0xFFFFFF;
    std::uint64_t hash = 1469598103934665603ull ^ static_cast<std::uint64_t>(lod);
    hash = (hash ^ reinterpret_cast<std::uintptr_t>(cloth)) * 1099511628211ull;
    if (cloth == nullptr) {
        return hash;
    }
    for (std::uint32_t index = 0; index < count; ++index) {
        hash = (hash ^ reinterpret_cast<std::uintptr_t>(cloth[index])) * 1099511628211ull;
    }
    return hash;
}

std::uint64_t ClothPointerHash(const unsigned char* model) {
    __try {
        return ClothPointerHashUnguarded(model);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return ~0ull;  // forces a walk, which has its own guard
    }
}

// Flush thread: does this skinned model need its visible meshes walked?
bool SkinnedSurfacesMayHaveChanged(std::uint32_t handle, const void* model) {
    if (handle >= g_rwSkinWalkModel.size()) {
        g_rwSkinWalkModel.resize(static_cast<std::size_t>(handle) + 1, nullptr);
        g_rwSkinClothHash.resize(static_cast<std::size_t>(handle) + 1, 0);
        g_rwSkinMarkSeen.resize(static_cast<std::size_t>(handle) + 1, 0);
        g_rwSkinMarkSeenPrev.resize(static_cast<std::size_t>(handle) + 1, 0);
    }
    const std::uint64_t clothHash = ClothPointerHash(static_cast<const unsigned char*>(model));
    // Marked since either of the last two builds: a MarkDirty that lands
    // after this flush's commit pass is committed by the next flush.
    const std::uint32_t marks =
        g_rwMarkDirtyCount[handle & 0xFFFF].load(std::memory_order_acquire);
    const bool committed = !g_skinnedSurfaceRebuildHooked ||
                           marks != g_rwSkinMarkSeen[handle] ||
                           g_rwSkinMarkSeen[handle] != g_rwSkinMarkSeenPrev[handle];
    g_rwSkinMarkSeenPrev[handle] = g_rwSkinMarkSeen[handle];
    g_rwSkinMarkSeen[handle] = marks;
    const bool walk = committed || g_rwSkinWalkModel[handle] != model ||
                      g_rwSkinClothHash[handle] != clothHash;
    g_rwSkinWalkModel[handle] = model;
    g_rwSkinClothHash[handle] = clothHash;
    ++(walk ? g_rwSkinWalks : g_rwSkinWalkSkips);
    return walk;
}

void ReadSkinnedState(D2RWModel& entry, const unsigned char* model) {
    entry.jointBuffer[0] = ReadAt<void*>(model, 0x2008);
    entry.jointBuffer[1] = ReadAt<void*>(model, 0x2008 + 0x38);
    entry.jointCpu = ReadAt<const void*>(model, 0x1FF8);
    entry.jointCount = ReadAt<std::uint32_t>(model, 0x2000) & 0xFFFFFF;
    entry.currentJointBuffer = model[0x1FB2];
    entry.previousJointBuffer = model[0x1FB3];
    entry.lodIndex = ReadAt<std::int32_t>(model, 0x1FB8);
    entry.visibleMeshCount = ReadAt<std::int32_t>(model, 0x1F40);
    entry.visibleMeshIndices = reinterpret_cast<const std::int32_t*>(model + 0x1E40);
}

RwSurfaceSignature ReadSurfaceSignature(const unsigned char* model, bool skinned) {
    RwSurfaceSignature signature{};
    const auto* list = ReadAt<const unsigned char*>(model, 0x1C00);
    if (list != nullptr) {
        signature.data = ReadAt<const void*>(list, 0);
        signature.count = ReadAt<std::uint32_t>(list, 8) & 0xFFFFFF;
    }
    if (skinned) {
        // Skinned surfaces come from the visible meshes, not the list.
        signature = {};
        signature.lod = ReadAt<std::int32_t>(model, 0x1FB8);
        std::uint64_t hash = 1469598103934665603ull;
        const auto mix = [&hash](std::uint64_t value) {
            hash = (hash ^ value) * 1099511628211ull;
        };
        if (ReadSkinnedSurfaces(model)) {
            for (std::uint32_t index = 0; index < g_skinnedRead.count; ++index) {
                const SkinnedSurfaceRead& read = g_skinnedRead.surfaces[index];
                mix(reinterpret_cast<std::uintptr_t>(read.material));
                mix(reinterpret_cast<std::uintptr_t>(read.geometry));
                mix(read.jointOffset);
                mix(read.firstIndex);
                mix(read.numIndices);
                mix(reinterpret_cast<std::uintptr_t>(read.indexBuffer));
            }
            signature.count = g_skinnedRead.count;
        }
        signature.contents = hash;
    }
    return signature;
}

// Re-reads a model's surfaces into a new slice when its list changed.
// Returns true when it did.
bool RefreshModelSurfaces(D2RWModel& entry, const unsigned char* model, std::uint32_t handle) {
    if (handle >= g_rwSurfaceListSeen.size()) {
        g_rwSurfaceListSeen.resize(static_cast<std::size_t>(handle) + 1);
    }
    const RwSurfaceSignature signature =
        ReadSurfaceSignature(model, (entry.flags & kRwSkinned) != 0);
    if (signature == g_rwSurfaceListSeen[handle]) {
        return false;
    }
    if ((entry.flags & kRwSkinned) != 0 && g_skinnedReadFaulted) {
        return false;  // keep the last good surfaces; retry next build
    }
    g_rwSurfaceListSeen[handle] = signature;
    if ((entry.flags & kRwSkinned) != 0) {
        AppendSkinnedSurfaces(entry);  // from the read the signature just made
    } else {
        AppendModelSurfaces(entry, model);
    }
    ++g_rwSurfaceRereads;
    return true;
}

// Fills an entry from a model the live list holds right now.
bool FillRenderWorldEntry(D2RWModel& entry, void* model, std::uint16_t handle) {
    std::uintptr_t vtable = 0;
    memcpy(&vtable, model, sizeof(vtable));
    const bool skinned = vtable == g_executableBase + g_layout->skinnedModelVtable.rva;
    std::uint8_t modelClass = skinned ? kRwClassSkinned : kRwClassStatic;
    if (!skinned && vtable != g_executableBase + g_layout->renderModelStaticVtable.rva) {
        bool known = false;
        if (g_layout == &kSteamLayout) {
            for (const RwExtraClass& extra : kSteamRwExtraClasses) {
                if (vtable == g_executableBase + extra.vtableRva) {
                    modelClass = extra.modelClass;
                    known = true;
                    break;
                }
            }
        }
        if (!known) {
            return false;
        }
    }
    const auto* bytes = static_cast<const unsigned char*>(model);
    entry = {};
    entry.model = model;
    entry.handle = handle;
    entry.lod = bytes[0x1C10];
    const void* asset = nullptr;
    memcpy(&asset, bytes + kRenderModelOwnerOffset, sizeof(asset));
    entry.assetId = reinterpret_cast<std::uintptr_t>(asset);
    memcpy(entry.world, bytes + kRenderModelMatrixOffset, sizeof(entry.world));
    memcpy(entry.prevWorld, entry.world, sizeof(entry.prevWorld));
    entry.flags = kRwAlive;
    entry.modelClass = modelClass;
    entry.visibility = ReadRenderModelVisibility(bytes);
    if (skinned) {
        entry.flags |= kRwSkinned;
    }
    if (bytes[kRenderModelAssemblyPartOffset] == 1) {
        entry.flags |= kRwAssemblyPart;
    }
    if (SourceModelIsFirstPerson(model)) {
        entry.flags |= kRwFirstPerson;
    }
    if (g_layout == &kSteamLayout) {
        if (handle >= g_rwSurfaceListSeen.size()) {
            g_rwSurfaceListSeen.resize(static_cast<std::size_t>(handle) + 1);
        }
        g_rwSurfaceListSeen[handle] = {};
        NoteModelTime(handle, bytes);
        NoteModelDraw(handle, bytes);
        RefreshModelSurfaces(entry, bytes, handle);
        if (skinned) {
            ReadSkinnedState(entry, bytes);
            g_rwSkinnedHandles.push_back(handle);
        }
    }
    return true;
}

void NoteRenderWorldMoved(const SourceWorldView& view, void* model, std::uint16_t handle) {
    if (handle >= g_rwSlotPointer.size() || g_rwSlotPointer[handle] != model ||
        !SourceModelRegistered(view, model, handle)) {
        return;
    }
    D2RWModel& entry = g_rwModels[handle];
    if ((entry.flags & kRwAlive) == 0) {
        return;
    }
    const auto* bytes = static_cast<const unsigned char*>(model);
    NoteModelDraw(handle, bytes);
    NoteModelTime(handle, bytes);
    if ((entry.flags & kRwMoved) != 0) {
        // A later flush of the same world in this frame (merged into one
        // snapshot) may have re-blended it: keep world equal to what the cull
        // job reads; prevWorld stays the last frame's.
        memcpy(entry.world, bytes + kRenderModelMatrixOffset, sizeof(entry.world));
        return;
    }
    float world[16];
    memcpy(world, bytes + kRenderModelMatrixOffset, sizeof(world));
    if (entry.lod != bytes[0x1C10]) {
        ++g_rwStats.lodChanges;
    }
    entry.lod = bytes[0x1C10];
    entry.visibility = ReadRenderModelVisibility(bytes);
    if (g_layout == &kSteamLayout && (entry.flags & kRwGeometryChanged) == 0 &&
        RefreshModelSurfaces(entry, bytes, handle)) {
        entry.flags |= kRwGeometryChanged;
        g_rwGeometryChanged.push_back(handle);
    }
    if (memcmp(world, entry.world, sizeof(world)) == 0) {
        return;
    }
    memcpy(entry.prevWorld, entry.world, sizeof(entry.prevWorld));
    memcpy(entry.world, world, sizeof(entry.world));
    entry.flags |= kRwMoved;
    if (SourceModelIsFirstPerson(model)) {
        entry.flags |= kRwFirstPerson;
    } else {
        entry.flags &= static_cast<std::uint8_t>(~kRwFirstPerson);
    }
    g_rwMoved.push_back(handle);
}

// Re-read slices leave old ones behind; once the arrays are mostly garbage,
// copy the live slices into fresh arrays. Removed entries lose their slices.
void CompactRenderWorldGeometry(std::uint32_t handleCount) {
    std::size_t liveSurfaces = 0;
    for (std::uint32_t handle = 0; handle < handleCount && handle < g_rwModels.size(); ++handle) {
        if ((g_rwModels[handle].flags & kRwAlive) != 0) {
            liveSurfaces += g_rwModels[handle].surfaceCount;
        }
    }
    if (g_rwSurfaces.size() < 4096 || g_rwSurfaces.size() < liveSurfaces * 2) {
        return;
    }
    std::vector<D2RWSurface> surfaces;
    std::vector<D2RWStream> streams;
    surfaces.reserve(liveSurfaces + liveSurfaces / 4);
    streams.reserve(g_rwStreams.size() / 2);
    for (std::size_t index = 0; index < g_rwModels.size(); ++index) {
        D2RWModel& entry = g_rwModels[index];
        if (index >= handleCount || (entry.flags & kRwAlive) == 0) {
            entry.firstSurface = 0;
            entry.surfaceCount = 0;
            continue;
        }
        const std::uint32_t first = static_cast<std::uint32_t>(surfaces.size());
        for (std::uint32_t surface = 0; surface < entry.surfaceCount; ++surface) {
            D2RWSurface copy = g_rwSurfaces[entry.firstSurface + surface];
            const std::uint32_t firstStream = static_cast<std::uint32_t>(streams.size());
            for (std::uint32_t stream = 0; stream < copy.streamCount; ++stream) {
                streams.push_back(g_rwStreams[copy.firstStream + stream]);
            }
            copy.firstStream = firstStream;
            surfaces.push_back(copy);
        }
        entry.firstSurface = first;
    }
    // The kept slices take new references before the old arrays drop theirs.
    for (const D2RWSurface& surface : surfaces) {
        RetainBuffer(surface.indexBuffer);
    }
    for (const D2RWStream& stream : streams) {
        RetainBuffer(stream.buffer);
    }
    for (const D2RWSurface& surface : g_rwSurfaces) {
        ReleaseBuffer(surface.indexBuffer);
    }
    for (const D2RWStream& stream : g_rwStreams) {
        ReleaseBuffer(stream.buffer);
    }
    g_rwSurfaces.swap(surfaces);
    g_rwStreams.swap(streams);
    ++g_rwCompactions;
}

// Flush thread, after the engine flush and the source-level writes.
void BuildRenderWorldExport(void* world, bool worldRestarted, const PresentationContext& context,
                            bool hasContext, const std::vector<SourceDirtyModel>& dirty) {
    if (!g_renderWorldExportEnabled ||
        !(g_renderWorldExportLog ||
          g_renderWorldExportRequested.load(std::memory_order_acquire)) ||
        world == nullptr || world != ReadGameRenderWorld()) {
        return;
    }
    SourceWorldView view{};
    if (!ResolveSourceWorldView(world, view)) {
        return;
    }
    const std::uint64_t buildStart = ReadPerformanceCounter();
    D2_ZONE_BEGIN(zSlots, "export: slots");
    std::size_t addedBefore = g_rwAdded.size();
    std::size_t movedBefore = g_rwMoved.size();
    const std::uint32_t handleCount = std::min(view.modelCount, kRenderWorldExportMaxHandles);

    g_rwSnapshot.sequence = g_rwSnapshot.sequence + 1;  // odd: writing
    MemoryBarrier();

    const bool levelChanged = worldRestarted || world != g_rwWorld;
    // Two views can flush the same world in one frame: their events are
    // merged into one frame's snapshot.
    const bool newFrame = !hasContext || !g_rwHasSerial || context.serial != g_rwSerial ||
                          levelChanged;
    if (newFrame) {
        // Last frame's removed entries go, and moved entries settle.
        g_rwModels.resize(std::min<std::size_t>(g_rwModels.size(), g_rwSlotPointer.size()));
        for (std::uint32_t index : g_rwMoved) {
            if (index < g_rwModels.size()) {
                D2RWModel& entry = g_rwModels[index];
                entry.flags &= static_cast<std::uint8_t>(~kRwMoved);
                memcpy(entry.prevWorld, entry.world, sizeof(entry.prevWorld));
            }
        }
        g_rwAdded.clear();
        g_rwRemoved.clear();
        g_rwMoved.clear();
        for (std::uint32_t index : g_rwGeometryChanged) {
            if (index < g_rwModels.size()) {
                g_rwModels[index].flags &= static_cast<std::uint8_t>(~kRwGeometryChanged);
            }
        }
        g_rwGeometryChanged.clear();
        g_rwSnapshot.flags = 0;
        ++g_rwSnapshot.frameIndex;
        // The log counts only what this flush adds to the lists.
        addedBefore = 0;
        movedBefore = 0;
    }
    if (hasContext) {
        g_rwSerial = context.serial;
        g_rwHasSerial = true;
    }

    std::vector<D2RWModel> removedTail;
    if (levelChanged) {
        // Every model of the old world is reported removed, without reading it.
        for (const D2RWModel& entry : g_rwModels) {
            if ((entry.flags & kRwAlive) != 0) {
                removedTail.push_back(entry);
                removedTail.back().flags =
                    static_cast<std::uint8_t>((entry.flags & ~(kRwAlive | kRwMoved)) | kRwRemoved);
            }
        }
        ClearRenderWorldExport();
        g_rwWorld = world;
        ++g_rwSnapshot.worldGeneration;
        g_rwSnapshot.flags |= 1U;
    } else {
        // Keep removed entries reported earlier in this frame (second view).
        for (std::size_t index = g_rwSlotPointer.size(); index < g_rwModels.size(); ++index) {
            removedTail.push_back(g_rwModels[index]);
        }
        g_rwRemoved.clear();
        g_rwModels.resize(g_rwSlotPointer.size());
        // Handles past a shrunken list count are gone.
        for (std::size_t handle = handleCount; handle < g_rwModels.size(); ++handle) {
            const D2RWModel& entry = g_rwModels[handle];
            if ((entry.flags & kRwAlive) != 0) {
                removedTail.push_back(entry);
                removedTail.back().flags = static_cast<std::uint8_t>(
                    (entry.flags & ~(kRwAlive | kRwMoved)) | kRwRemoved);
            }
        }
        if (handleCount < g_rwSlotPointer.size()) {
            g_rwMoved.erase(std::remove_if(g_rwMoved.begin(), g_rwMoved.end(),
                                           [handleCount](std::uint32_t index) {
                                               return index >= handleCount;
                                           }),
                            g_rwMoved.end());
            g_rwAdded.erase(std::remove_if(g_rwAdded.begin(), g_rwAdded.end(),
                                           [handleCount](std::uint32_t index) {
                                               return index >= handleCount;
                                           }),
                            g_rwAdded.end());
            g_rwSlotPointer.resize(handleCount);
        }
    }
    g_rwModels.resize(handleCount);
    g_rwSlotPointer.resize(handleCount, nullptr);

    // Additions and removals: compare each slot with the pointer seen last time.
    for (std::uint32_t handle = 0; handle < handleCount; ++handle) {
        void* const model = view.models[handle];
        void*& seen = g_rwSlotPointer[handle];
        if (model == seen) {
            continue;
        }
        D2RWModel& entry = g_rwModels[handle];
        if ((entry.flags & kRwAlive) != 0) {
            removedTail.push_back(entry);
            removedTail.back().flags = static_cast<std::uint8_t>(
                (entry.flags & ~(kRwAlive | kRwMoved)) | kRwRemoved);
        }
        entry = {};
        seen = model;
        if (model != nullptr &&
            FillRenderWorldEntry(entry, model, static_cast<std::uint16_t>(handle))) {
            g_rwAdded.push_back(handle);
            if (entry.modelClass > kRwClassSkinned) {
                g_rwPolled.push_back(handle);
            }
        }
    }
    const std::uint64_t phaseSlots = ReadPerformanceCounter();
    D2_ZONE_END(zSlots);
    D2_ZONE_BEGIN(zMoves, "export: moves");
    // Moves: models dirtied this tick, their linked models, and every model
    // the source-level layer rewrites each frame.
    for (const SourceDirtyModel& entry : dirty) {
        NoteRenderWorldMoved(view, entry.model, entry.handle);
        if (entry.handle < g_rwSlotPointer.size() &&
            g_rwSlotPointer[entry.handle] == entry.model &&
            SourceModelRegistered(view, entry.model, entry.handle)) {
            void* linked = nullptr;
            memcpy(&linked, static_cast<unsigned char*>(entry.model) +
                                kRenderModelLinkedModelOffset, sizeof(linked));
            if (linked != nullptr && linked != entry.model) {
                std::uint16_t linkedHandle = 0;
                memcpy(&linkedHandle, static_cast<unsigned char*>(linked) +
                                          kRenderModelHandleOffset, sizeof(linkedHandle));
                NoteRenderWorldMoved(view, linked, linkedHandle);
            }
        }
    }
    for (std::uint32_t index : g_sourceActive) {
        const SourceTrack& track = g_sourceTracks[index];
        if (track.model != nullptr && track.world == world) {
            NoteRenderWorldMoved(view, track.model, track.handle);
        }
    }
    // Extra classes: compared every build. Entries that left go from the list.
    g_rwPolled.erase(std::remove_if(g_rwPolled.begin(), g_rwPolled.end(),
                                    [](std::uint32_t handle) {
                                        return handle >= g_rwModels.size() ||
                                               (g_rwModels[handle].flags & kRwAlive) == 0 ||
                                               g_rwModels[handle].modelClass <= kRwClassSkinned;
                                    }),
                     g_rwPolled.end());
    for (std::uint32_t handle : g_rwPolled) {
        NoteRenderWorldMoved(view, g_rwModels[handle].model,
                             static_cast<std::uint16_t>(handle));
    }
    const std::uint64_t phaseMoves = ReadPerformanceCounter();
    D2_ZONE_END(zMoves);
    D2_ZONE_BEGIN(zSkinned, "export: skinned");
    // Skinned: joint buffer index, LOD and visible meshes change every frame.
    g_rwSkinnedHandles.erase(
        std::remove_if(g_rwSkinnedHandles.begin(), g_rwSkinnedHandles.end(),
                       [](std::uint32_t handle) {
                           return handle >= g_rwModels.size() ||
                                  (g_rwModels[handle].flags & kRwAlive) == 0 ||
                                  g_rwModels[handle].modelClass != kRwClassSkinned;
                       }),
        g_rwSkinnedHandles.end());
    const std::uint64_t skinWalkStart = ReadPerformanceCounter();
    D2_ZONE_BEGIN(zSkinWalk, "export: skinned walk");
    // Always on: one skipped model per build is walked anyway (round robin),
    // and refreshed if the skip rule ever missed a change. With
    // RenderWorldExportLog every skipped model is checked each 64th frame.
    static std::size_t skipCheckCursor = 0;
    const std::uint32_t roundRobinHandle =
        g_rwSkinnedHandles.empty()
            ? 0xFFFFFFFFu
            : g_rwSkinnedHandles[skipCheckCursor++ % g_rwSkinnedHandles.size()];
    for (std::uint32_t handle : g_rwSkinnedHandles) {
        D2RWModel& entry = g_rwModels[handle];
        if (SourceModelRegistered(view, entry.model, static_cast<std::uint16_t>(handle))) {
            const auto* bytes = static_cast<const unsigned char*>(entry.model);
            NoteModelTime(handle, bytes);
            ReadSkinnedState(entry, bytes);
            if ((entry.flags & kRwGeometryChanged) == 0 &&
                SkinnedSurfacesMayHaveChanged(handle, entry.model)) {
                if (RefreshModelSurfaces(entry, bytes, handle)) {
                    entry.flags |= kRwGeometryChanged;
                    g_rwGeometryChanged.push_back(handle);
                } else if (g_skinnedReadFaulted) {
                    g_rwSkinWalkModel[handle] = nullptr;  // walk again next build
                }
            } else if ((handle == roundRobinHandle ||
                        (g_renderWorldExportLog && (g_rwSnapshot.frameIndex & 63) == 0)) &&
                       (entry.flags & kRwGeometryChanged) == 0 &&
                       handle < g_rwSurfaceListSeen.size()) {
                // Proof of the skip rule: the walk it saved would have found
                // the same surfaces.
                ++g_rwSkinSkipChecks;
                const RwSurfaceSignature check = ReadSurfaceSignature(bytes, true);
                if (!g_skinnedReadFaulted && !(check == g_rwSurfaceListSeen[handle])) {
                    ++g_rwSkinSkipMismatches;
                    static std::uint32_t logged = 0;
                    if (logged < 24) {
                        ++logged;
                        const RwSurfaceSignature& seen = g_rwSurfaceListSeen[handle];
                        Log("Render-world export: skip mismatch handle %u model %p vtable "
                            "+0x%llX: lod %d->%d, surfaces %u->%u, marks %u, "
                            "linked %p, frame %u",
                            handle, entry.model,
                            static_cast<unsigned long long>(
                                ReadAt<std::uintptr_t>(bytes, 0) - g_executableBase),
                            seen.lod, check.lod, seen.count, check.count,
                            g_rwMarkDirtyCount[handle & 0xFFFF].load(
                                std::memory_order_relaxed),
                            ReadAt<const void*>(bytes, kRenderModelLinkedModelOffset),
                            g_rwSnapshot.frameIndex);
                    }
                    // Publish what the walk found; the miss stays counted.
                    if (RefreshModelSurfaces(entry, bytes, handle)) {
                        entry.flags |= kRwGeometryChanged;
                        g_rwGeometryChanged.push_back(handle);
                    }
                }
            }
        }
    }
    D2_ZONE_END(zSkinWalk);
    const std::uint64_t skinWalkEnd = ReadPerformanceCounter();
    // Palettes the pose upload would send this frame (extension bit 2).
    if (!g_rwPaletteChecksums) {
        g_rwPaletteChecksums.reset(new std::atomic<std::uint64_t>[kRenderWorldExportMaxHandles]());
    }
    for (std::uint32_t handle : g_rwPaletteHandlesLast) {
        if (handle < kRenderWorldExportMaxHandles) {
            g_rwPaletteChecksums[handle].store(0, std::memory_order_relaxed);
        }
        if (handle < g_rwSkinPalettes.size()) {
            g_rwSkinPalettes[handle] = {};
        }
    }
    g_rwPaletteHandlesLast.clear();
    g_rwSkinPalettes.resize(g_rwModels.size());
    D2_ZONE_BEGIN(zPalettes, "export: skinned palettes");
    g_rwPaletteUndrawn.clear();
    g_rwPaletteBuildOnly.clear();
    AcquireSRWLockExclusive(&g_buildPaletteLock);
    g_buildPaletteFrame = 0xFFFFFFFFu;
    g_rwPaletteContextValid = ReadPresentationContext(g_rwPaletteContext);
    for (std::uint32_t handle : g_rwSkinnedHandles) {
        D2RWModel& entry = g_rwModels[handle];
        if (SourceModelRegistered(view, entry.model, static_cast<std::uint16_t>(handle))) {
            BuildSkinPalette(handle, entry.model);
            g_rwPaletteHandlesLast.push_back(handle);
        }
    }
    g_rwPaletteEvaluated += g_rwPaletteUndrawn.size();
    const std::uint64_t paletteParallelStart = ReadPerformanceCounter();
    std::for_each(std::execution::par, g_rwPaletteUndrawn.begin(), g_rwPaletteUndrawn.end(),
                  [](std::uint32_t handle) { EvaluateBuildPalette(handle, true); });
    std::for_each(std::execution::par, g_rwPaletteBuildOnly.begin(), g_rwPaletteBuildOnly.end(),
                  [](std::uint32_t handle) { EvaluateBuildPalette(handle, false); });
    g_rwPaletteBuildEvaluated += g_rwPaletteBuildOnly.size();
    g_buildPaletteFrame = g_rwSnapshot.frameIndex;
    ReleaseSRWLockExclusive(&g_buildPaletteLock);
    D2_ZONE_END(zPalettes);
    const std::uint64_t phaseSkinned = ReadPerformanceCounter();
    D2_ZONE_END(zSkinned);
    D2_ZONE_BEGIN(zRigid, "export: rigid");
    // Rigid models need no per-build pass: their surface list pointer (+0x1C00)
    // changes after creation only in the variant switch 0x268B10, which ends
    // with MarkDirty, so the moves pass above re-reads it (static read of all
    // +0x1C00 writers; skinned lists are walked above).
    const std::uint64_t phaseRigid = ReadPerformanceCounter();
    D2_ZONE_END(zRigid);
    D2_ZONE_BEGIN(zPublish, "export: compact+publish");
    CompactRenderWorldGeometry(handleCount);

    for (const D2RWModel& entry : removedTail) {
        g_rwRemoved.push_back(static_cast<std::uint32_t>(g_rwModels.size()));
        g_rwModels.push_back(entry);
    }

    g_rwSnapshot.version = kRenderWorldExportVersion;
    g_rwSnapshot.world = world;
    g_rwSnapshot.handleCount = handleCount;
    g_rwSnapshot.modelCount = static_cast<std::uint32_t>(g_rwModels.size());
    g_rwSnapshot.models = g_rwModels.data();
    g_rwSnapshot.addedCount = static_cast<std::uint32_t>(g_rwAdded.size());
    g_rwSnapshot.added = g_rwAdded.data();
    g_rwSnapshot.removedCount = static_cast<std::uint32_t>(g_rwRemoved.size());
    g_rwSnapshot.removed = g_rwRemoved.data();
    g_rwSnapshot.movedCount = static_cast<std::uint32_t>(g_rwMoved.size());
    g_rwSnapshot.moved = g_rwMoved.data();
    g_rwSnapshot.surfaces = g_rwSurfaces.data();
    g_rwSnapshot.surfaceCount = static_cast<std::uint32_t>(g_rwSurfaces.size());
    g_rwSnapshot.streams = g_rwStreams.data();
    g_rwSnapshot.streamCount = static_cast<std::uint32_t>(g_rwStreams.size());
    g_rwSnapshot.vertexDecls = kD2VertexDecls;
    g_rwSnapshot.vertexDeclCount = static_cast<std::uint32_t>(std::size(kD2VertexDecls));
    RefreshModelTimes(handleCount);
    g_rwSnapshot.extensions = 7;
    g_rwSnapshot.modelTimes = g_rwModelTimes.data();
    g_rwSnapshot.modelDraw = g_rwModelDraw.data();
    g_rwSkinPalettes.resize(g_rwModels.size());  // removed tail: no palette
    g_rwSnapshot.skinPalettes = g_rwSkinPalettes.data();
    g_rwSnapshot.viewParms = &g_viewParms;
    MemoryBarrier();
    g_rwSnapshot.sequence = g_rwSnapshot.sequence + 1;  // even: stable
    const std::uint64_t phasePublish = ReadPerformanceCounter();
    D2_ZONE_END(zPublish);
    D2_ZONE_BEGIN(zStatic, "export: static world");
    BuildStaticWorldExport(world);
    D2_ZONE_END(zStatic);

    const std::uint64_t buildEnd = ReadPerformanceCounter();
    g_rwStats.phaseTicks[0] += phaseSlots - buildStart;
    g_rwStats.phaseTicks[1] += phaseMoves - phaseSlots;
    g_rwStats.phaseTicks[2] += phaseSkinned - phaseMoves;
    g_rwStats.phaseTicks[3] += phaseRigid - phaseSkinned;
    g_rwStats.phaseTicks[4] += phasePublish - phaseRigid;
    g_rwStats.phaseTicks[5] += buildEnd - phasePublish;
    g_rwStats.phaseTicks[6] += skinWalkEnd - skinWalkStart;
    g_rwStats.phaseTicks[7] += paletteParallelStart - skinWalkEnd;
    g_rwStats.phaseTicks[8] += phaseSkinned - paletteParallelStart;
    ++g_rwStats.builds;
    g_rwStats.ticks += buildEnd - buildStart;
    g_rwStats.added += g_rwAdded.size() >= addedBefore ? g_rwAdded.size() - addedBefore : 0;
    g_rwStats.moved += g_rwMoved.size() >= movedBefore ? g_rwMoved.size() - movedBefore : 0;
    g_rwStats.removed += removedTail.size();
    if (g_renderWorldExportLog) {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        if (g_rwStats.lastLog == 0) {
            g_rwStats.lastLog = buildEnd;
        } else if (buildEnd - g_rwStats.lastLog >=
                   static_cast<std::uint64_t>(frequency.QuadPart)) {
            std::uint64_t alive = 0;
            std::uint64_t skinned = 0;
            std::uint64_t firstPerson = 0;
            for (std::uint32_t handle = 0; handle < g_rwSnapshot.handleCount; ++handle) {
                const std::uint8_t flags = g_rwModels[handle].flags;
                alive += (flags & kRwAlive) != 0;
                skinned += (flags & kRwSkinned) != 0;
                firstPerson += (flags & kRwFirstPerson) != 0;
            }
            Log("RenderWorldExport: frame %u generation %u handles %u alive %llu "
                "(skinned %llu, first-person %llu); last second: builds %llu added %llu "
                "removed %llu moved %llu lodChanges %llu, build %.3f ms avg.",
                g_rwSnapshot.frameIndex, g_rwSnapshot.worldGeneration, g_rwSnapshot.handleCount,
                static_cast<unsigned long long>(alive), static_cast<unsigned long long>(skinned),
                static_cast<unsigned long long>(firstPerson),
                static_cast<unsigned long long>(g_rwStats.builds),
                static_cast<unsigned long long>(g_rwStats.added),
                static_cast<unsigned long long>(g_rwStats.removed),
                static_cast<unsigned long long>(g_rwStats.moved),
                static_cast<unsigned long long>(g_rwStats.lodChanges),
                g_rwStats.builds != 0
                    ? static_cast<double>(g_rwStats.ticks) * 1000.0 /
                          static_cast<double>(frequency.QuadPart) /
                          static_cast<double>(g_rwStats.builds)
                    : 0.0);
            if (g_rwStats.builds != 0) {
                const double toMs = 1000.0 / static_cast<double>(frequency.QuadPart) /
                                    static_cast<double>(g_rwStats.builds);
                const auto& t = g_rwStats.phaseTicks;
                Log("RenderWorldExport build phases (ms/build): slots %.3f moves %.3f "
                    "skinned %.3f (%zu models) rigid %.3f (%.0f models) publish %.3f "
                    "static %.3f.",
                    t[0] * toMs, t[1] * toMs, t[2] * toMs, g_rwSkinnedHandles.size(),
                    t[3] * toMs,
                    static_cast<double>(g_rwStats.rigidVisited) /
                        static_cast<double>(g_rwStats.builds),
                    t[4] * toMs, t[5] * toMs);
                Log("RenderWorldExport skinned split (ms/build): state+walk %.3f, palette "
                    "prep (serial) %.3f, off-screen evaluation (parallel) %.3f.",
                    t[6] * toMs, t[7] * toMs, t[8] * toMs);
                Log("RenderWorldExport palettes: last second %llu evaluated off screen "
                    "(parallel), %llu left to the upload hook (%llu build-time palettes for "
                    "them); skinned walks %llu, "
                    "skipped (not committed, cloth unchanged) %llu; skip checks %llu, "
                    "mismatches %llu (since start).",
                    static_cast<unsigned long long>(g_rwPaletteEvaluated),
                    static_cast<unsigned long long>(g_rwPaletteHooked),
                    static_cast<unsigned long long>(g_rwPaletteBuildEvaluated),
                    static_cast<unsigned long long>(g_rwSkinWalks),
                    static_cast<unsigned long long>(g_rwSkinWalkSkips),
                    static_cast<unsigned long long>(g_rwSkinSkipChecks),
                    static_cast<unsigned long long>(g_rwSkinSkipMismatches));
                Log("RenderWorldExport drawn views (since start): model matrices written "
                    "%llu, by the main view %llu, written again by a second view in the "
                    "same frame %llu.",
                    static_cast<unsigned long long>(g_drawnStamped.load()),
                    static_cast<unsigned long long>(g_drawnStampedMain.load()),
                    static_cast<unsigned long long>(g_drawnRewritten.load()));
                Log("RenderWorldExport draw owners (since start): model surface draws "
                    "tagged %llu, static-world batches tagged %llu opaque / %llu wind / %llu "
                    "decal / %llu other recorders (no item %llu, no ids %llu).",
                    static_cast<unsigned long long>(g_drawOwnerSets.load()),
                    static_cast<unsigned long long>(g_staticOwnerSets[0].load()),
                    static_cast<unsigned long long>(g_staticOwnerSets[1].load()),
                    static_cast<unsigned long long>(g_staticOwnerSets[2].load()),
                    static_cast<unsigned long long>(StaticOwnerSetsFrom(7)),
                    static_cast<unsigned long long>(g_staticOwnerNoInstanceSlot.load()),
                    static_cast<unsigned long long>(g_staticOwnerNoIds.load()));
                Log("RenderWorldExport shadow owners (since start): shadow jobs %llu, "
                    "dynamic caster draws tagged %llu, static batches tagged %llu (no view "
                    "%llu, no model %llu, no ids %llu).",
                    static_cast<unsigned long long>(g_shadowJobs.load()),
                    static_cast<unsigned long long>(g_shadowOwnerSets[0].load()),
                    static_cast<unsigned long long>(g_shadowOwnerSets[1].load()),
                    static_cast<unsigned long long>(g_shadowOwnerNoView.load()),
                    static_cast<unsigned long long>(g_shadowOwnerNoModel.load()),
                    static_cast<unsigned long long>(g_shadowOwnerNoIds.load()));
                Log("RenderWorldExport pass tasks (since start): SSAO %llu, SCREENSHADOWS %llu, "
                    "RENDER_WATER %llu.",
                    static_cast<unsigned long long>(g_passCalls[1].load()),
                    static_cast<unsigned long long>(g_passCalls[2].load()),
                    static_cast<unsigned long long>(g_passCalls[3].load()));
                Log("RenderWorldExport draw matrices (since start): 0x319BB0 builds %llu, "
                    "main view %llu (last other view %p, main %p), same model again in "
                    "a frame %llu, calls from other sites %llu.",
                    static_cast<unsigned long long>(g_drawCalls.load()),
                    static_cast<unsigned long long>(g_drawCallsMain.load()),
                    g_drawLastOtherView.load(), g_mainViewDef.load(),
                    static_cast<unsigned long long>(g_drawCallsRepeat.load()),
                    static_cast<unsigned long long>(g_drawCallsOtherSite.load()));
            }
            std::array<std::uint64_t, 8> classes{};
            for (std::uint32_t handle = 0; handle < g_rwSnapshot.handleCount; ++handle) {
                const D2RWModel& entry = g_rwModels[handle];
                if ((entry.flags & kRwAlive) != 0 && entry.modelClass < classes.size()) {
                    ++classes[entry.modelClass];
                }
            }
            Log("RenderWorldExport classes: static %llu skinned %llu imposter %llu swarm %llu "
                "assembly %llu base %llu gui %llu.",
                static_cast<unsigned long long>(classes[0]),
                static_cast<unsigned long long>(classes[1]),
                static_cast<unsigned long long>(classes[2]),
                static_cast<unsigned long long>(classes[3]),
                static_cast<unsigned long long>(classes[4]),
                static_cast<unsigned long long>(classes[5]),
                static_cast<unsigned long long>(classes[6]));
            {
                std::uint32_t unknownDecl = 0;
                std::uint32_t notIndexed = 0;
                std::uint32_t bufferMismatch = 0;
                const void* instanceBuffer = StaticWorldInstanceBuffer();
                const void* bufferVtable = instanceBuffer != nullptr
                    ? *static_cast<void* const*>(instanceBuffer)
                    : nullptr;
                const auto vtableOf = [](const void* object) {
                    return object != nullptr ? *static_cast<void* const*>(object) : nullptr;
                };
                for (const D2RWSurface& surface : g_rwSurfaces) {
                    unknownDecl += surface.declId == 0xFFFFFFFFu;
                    notIndexed += surface.indexBuffer == nullptr;
                    if (bufferVtable != nullptr && surface.indexBuffer != nullptr &&
                        vtableOf(surface.indexBuffer) != bufferVtable) {
                        ++bufferMismatch;
                    }
                }
                for (const D2RWStream& stream : g_rwStreams) {
                    if (bufferVtable != nullptr && stream.buffer != nullptr &&
                        vtableOf(stream.buffer) != bufferVtable) {
                        ++bufferMismatch;
                    }
                }
                {
                    std::unordered_set<const void*> materials;
                    for (const D2RWSurface& surface : g_rwSurfaces) {
                        if (surface.material != nullptr) {
                            materials.insert(surface.material);
                        }
                    }
                    // Static world materials too (the RT side reads both).
                    CollectStaticWorldMaterials(materials);
                    std::uint32_t resolved = 0, defaults = 0, alphaTest = 0, noSrv = 0, noResource = 0;
                    std::uint32_t noImage = 0, noFormat = 0, srvNoResource = 0;
                    std::uint32_t formatChecked = 0, formatMismatch = 0;
                    for (const void* material : materials) {
                        D2RWMaterialTextures textures{};
                        if (D2RW_MaterialTextures(material, &textures)) {
                            ++resolved;
                            noSrv += textures.albedoSRV == nullptr;
                            noResource += textures.albedoResource == nullptr;
                            noFormat += textures.albedoResource != nullptr &&
                                        textures.albedoViewFormat == 0;
                            srvNoResource += textures.albedoSRV != nullptr &&
                                             textures.albedoResource == nullptr;
                            if (textures.albedoSRV != nullptr) {
                                // The exported format must equal the one the
                                // game created its SRV with.
                                D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
                                static_cast<ID3D11ShaderResourceView*>(textures.albedoSRV)
                                    ->GetDesc(&desc);
                                ++formatChecked;
                                formatMismatch +=
                                    static_cast<std::uint32_t>(desc.Format) !=
                                    textures.albedoViewFormat;
                            }
                        }
                        defaults += (textures.flags & D2RW_MATERIAL_DEFAULT_VALUE) != 0;
                        alphaTest += (textures.flags & D2RW_MATERIAL_ALPHA_TEST) != 0;
                        noImage += (textures.flags & D2RW_MATERIAL_NO_IMAGE) != 0;
                    }
                    Log("RenderWorldExport materials: %zu distinct, albedo view %u (default value %u), "
                        "SRV not yet created %u, not resident %u (with a stale SRV %u), no image %u, "
                        "resident without a view format %u, view format checked against the game's "
                        "SRV %u (mismatch %u), alpha test %u.",
                        materials.size(), resolved, defaults, noSrv, noResource, srvNoResource,
                        noImage, noFormat, formatChecked, formatMismatch, alphaTest);
                    // Which texture parameters the game actually binds: per
                    // parameter name, materials holding it and how many of
                    // those views have an SRV (built only for parameters the
                    // bound shaders declare, 0x2C3630).
                    const auto* declTable = ReadAt<const unsigned char*>(
                        reinterpret_cast<const unsigned char*>(g_executableBase), 0x32F3538);
                    struct ParamStats {
                        std::uint32_t index = 0;
                        std::uint32_t materials = 0;
                        std::uint32_t withSrv = 0;
                    };
                    std::vector<std::pair<std::string, ParamStats>> params;
                    std::uint32_t samples = 0;
                    for (const void* materialPointer : materials) {
                        if (declTable == nullptr) {
                            break;
                        }
                        const auto* block = static_cast<const unsigned char*>(materialPointer) + 0x70;
                        const auto* values = ReadAt<const unsigned char*>(block, 0x00);
                        const auto* indices = ReadAt<const std::uint16_t*>(block, 0x10);
                        const std::uint32_t count = ReadAt<std::uint32_t>(block, 0x18) & 0xFFFFFF;
                        std::string sample;
                        for (std::uint32_t k = 0; values != nullptr && indices != nullptr && k < count; ++k) {
                            const auto* decl = ReadAt<const unsigned char*>(
                                declTable, 0xC290 + 8 * static_cast<std::size_t>(indices[k]));
                            if (decl == nullptr) {
                                continue;
                            }
                            const std::uint32_t type = ReadAt<std::uint32_t>(decl, 0x4C) & 0xF;
                            if (type != 1 && type != 2) {
                                continue;
                            }
                            const char* name = ReadAt<const char*>(decl, 0x8);
                            const std::string key =
                                reinterpret_cast<std::uintptr_t>(name) > 0x10000 ? std::string(name, strnlen(name, 64)) : "?";
                            const auto* textureView = ReadAt<const unsigned char*>(values + 16 * static_cast<std::size_t>(k), 0);
                            const bool hasSrv = textureView != nullptr && ReadAt<const void*>(textureView, 0x30) != nullptr;
                            auto found = std::find_if(params.begin(), params.end(),
                                                      [&key](const auto& p) { return p.first == key; });
                            if (found == params.end()) {
                                params.push_back({key, ParamStats{indices[k], 0, 0}});
                                found = params.end() - 1;
                            }
                            ++found->second.materials;
                            found->second.withSrv += hasSrv;
                            if (samples < 4) {
                                sample += key + (hasSrv ? "(srv) " : " ");
                            }
                        }
                        if (samples < 4 && !sample.empty()) {
                            Log("RenderWorldExport material sample %s: %s", 
                                ReadMaterialName(static_cast<const unsigned char*>(materialPointer))
                                    ? ReadMaterialName(static_cast<const unsigned char*>(materialPointer)) : "-",
                                sample.c_str());
                            ++samples;
                        }
                    }
                    std::sort(params.begin(), params.end(), [](const auto& a, const auto& b) {
                        return a.second.materials > b.second.materials;
                    });
                    std::string summary;
                    for (std::size_t i = 0; i < params.size() && i < 16; ++i) {
                        char line[160];
                        snprintf(line, sizeof(line), "%s[%u] %u/%u; ", params[i].first.c_str(),
                                 params[i].second.index, params[i].second.withSrv,
                                 params[i].second.materials);
                        summary += line;
                    }
                    Log("RenderWorldExport texture params (name[index] with SRV/materials): %s",
                        summary.c_str());
                }
                {
                    // Skinned surfaces by source and GPU decl; the program's
                    // useSkinning bits (material +0x4A bits 0/1) and the CPU
                    // decl (idTriangles+0x70) tell blended from rigid.
                    std::uint32_t clothByDecl[14]{};
                    std::uint32_t meshByDecl[14]{};
                    std::uint32_t meshSkinProgram[14]{};
                    std::uint32_t cpuDiffers = 0;
                    bool sampled[14]{};
                    for (std::uint32_t handle : g_rwSkinnedHandles) {
                        const D2RWModel& entry = g_rwModels[handle];
                        if ((entry.flags & kRwAlive) == 0 ||
                            !ReadSkinnedSurfaces(static_cast<const unsigned char*>(entry.model))) {
                            continue;
                        }
                        for (std::uint32_t index = 0; index < g_skinnedRead.count; ++index) {
                            const SkinnedSurfaceRead& read = g_skinnedRead.surfaces[index];
                            const std::uint32_t decl = read.declId < 13 ? read.declId : 13;
                            if (read.cloth) {
                                ++clothByDecl[decl];
                                continue;
                            }
                            ++meshByDecl[decl];
                            const std::uint32_t program = (read.materialFlags >> 16) & 3;
                            meshSkinProgram[decl] += program != 0;
                            cpuDiffers += read.cpuDeclId != read.declId;
                            if (!sampled[decl]) {
                                sampled[decl] = true;
                                std::string strides;
                                for (std::uint32_t stream = 0; stream < read.streamCount; ++stream) {
                                    strides += std::to_string(read.streams[stream].stride) + "@" +
                                               std::to_string(read.streams[stream].byteOffset) + " ";
                                }
                                const auto* gpuDecl = ReadAt<const unsigned char*>(read.geometry, 0x90);
                                Log("RenderWorldExport skinned mesh decl %u: cpu decl %u, "
                                    "useSkinning bits %u, joint offset %u, joints %u, verts %u, "
                                    "streams %u [stride@offset: %s], decl object %p, material %s.",
                                    read.declId, read.cpuDeclId, program, read.jointOffset,
                                    entry.jointCount, read.vertexCount, read.streamCount,
                                    strides.c_str(), static_cast<const void*>(gpuDecl),
                                    read.materialName != nullptr ? read.materialName : "-");
                            }
                        }
                    }
                    std::string byDecl;
                    for (std::uint32_t decl = 0; decl < 14; ++decl) {
                        if (clothByDecl[decl] + meshByDecl[decl] == 0) {
                            continue;
                        }
                        char item[96];
                        snprintf(item, sizeof(item), "decl %u: mesh %u (skin program %u), cloth %u; ",
                                 decl, meshByDecl[decl], meshSkinProgram[decl], clothByDecl[decl]);
                        byDecl += item;
                    }
                    Log("RenderWorldExport skinned sources: %s mesh CPU decl differs %u.",
                        byDecl.c_str(), cpuDiffers);
                }
                LogViewParms();
                LogWindMaterials();
                std::uint32_t skinnedEmpty = 0;
                for (std::uint32_t handle : g_rwSkinnedHandles) {
                    const D2RWModel& entry = g_rwModels[handle];
                    skinnedEmpty += (entry.flags & kRwAlive) != 0 && entry.surfaceCount == 0;
                }
                Log("RenderWorldExport geometry: %zu surfaces, %zu streams, %zu skinned "
                    "(%u alive with 0 surfaces), re-reads %llu, compactions %llu, skinned read faults %llu, buffers rejected %llu; "
                    "unknown decl %u, not indexed %u, buffers not ID3D11Buffer %u%s.",
                    g_rwSurfaces.size(), g_rwStreams.size(), g_rwSkinnedHandles.size(),
                    skinnedEmpty, static_cast<unsigned long long>(g_rwSurfaceRereads),
                    static_cast<unsigned long long>(g_rwCompactions),
                    static_cast<unsigned long long>(g_rwSkinnedReadFaults),
                    static_cast<unsigned long long>(g_rwBuffersRejected),
                    unknownDecl, notIndexed, bufferMismatch,
                    bufferVtable == nullptr ? " (no static world to compare)" : "");
                for (std::uint32_t handle : g_rwSkinnedHandles) {
                    const D2RWModel& entry = g_rwModels[handle];
                    Log("RenderWorldExport skinned sample: handle %u surfaces %u joints %u "
                        "current %u lod %d visible %d first surface decl %u joint offset %u "
                        "material %s.", handle, entry.surfaceCount, entry.jointCount,
                        entry.currentJointBuffer, entry.lodIndex, entry.visibleMeshCount,
                        entry.surfaceCount != 0 ? g_rwSurfaces[entry.firstSurface].declId : 0,
                        entry.surfaceCount != 0 ? g_rwSurfaces[entry.firstSurface].jointOffset : 0,
                        entry.surfaceCount != 0 && g_rwSurfaces[entry.firstSurface].materialName
                            ? g_rwSurfaces[entry.firstSurface].materialName
                            : "-");
                    break;
                }
            }
            g_rwStats = {};
            g_rwPaletteEvaluated = 0;
            g_rwPaletteHooked = 0;
            g_rwPaletteBuildEvaluated = 0;
            g_rwSkinWalks = 0;
            g_rwSkinWalkSkips = 0;
            g_rwStats.lastLog = buildEnd;
        }
    }
}

// ---------------------------------------------------------------------------
// Static world export (D2RW_GetStaticWorld). Level geometry is not in the live
// list: the world model (arkStaticWorldModel at world+0x20518) draws it with
// DrawIndexedInstanced from GPU buffers built at load (no CPU copy survives).
// This hands over the D3D11 buffers and the draw list so a reader can copy the
// 48-byte instance records (3x4 matrices) once per world generation. Offsets:
// render-world-coverage.md, passes 7 and 7b. Steam only.
//
// Contract: rebuilt on the flush thread when the world model changes; read on
// the game thread between flushes (sequence even and unchanged). Pointers are
// valid until worldGeneration changes.
// ---------------------------------------------------------------------------

// D2RWStaticDraw::flags
enum : std::uint32_t {
    kStaticDrawEngineFlag = 0x01,  // the engine's draw entry +0x10 bit 0 (meaning unknown)
    kStaticDrawWind = 0x02,        // material +0x48 bit 6: wind-animated (vegetation)
    kStaticDrawAllStreams = 0x04,  // depth passes bind every stream too (alpha test, wind or
                                   // material +0x49 bit 0); color passes always bind all
    // Bits 16-23: the engine vertex decl id the draw is drawn with
    // ([[surfaceInfo+0x30]+0x12], 0x2BAE80 -> 0x2C3630 input layout), an index
    // into the snapshot's vertexDecls; 0xFF = unknown.
    kStaticDrawNoShadow = 0x08,    // material +0x48 bit 0 (castsShadow) clear, or no material:
                                   // not a shadow caster. It is still drawn in every other pass.
    kStaticDrawAlphaTest = 0x10,   // material +0x4B bit 4: the "alphatest" program option, ref 0.5
};

struct D2RWStaticStream {
    void* buffer;  // ID3D11Buffer*
    std::uint32_t byteOffset;
    std::uint32_t stride;
};
static_assert(sizeof(D2RWStaticStream) == 16, "D2RWStaticStream layout");

// One engine draw: instances [firstInstance, endInstance) of instanceBuffer,
// each drawn with this index range and these vertex streams (IASetVertexBuffers
// slots 0..streamCount-1 = streams[firstStream ...]).
struct D2RWStaticDraw {
    std::uint32_t firstInstance;
    std::uint32_t endInstance;    // exclusive
    std::uint32_t surfaceIndex;   // into surfaceInfos
    std::uint32_t flags;          // kStaticDraw*
    const void* material;         // idMaterial*
    const void* surfaceInfo;      // the engine's 0x50-byte surface info
    std::uint32_t indexFormat;    // DXGI_FORMAT: 57 R16_UINT or 42 R32_UINT
    std::uint32_t indexByteOffset;
    std::uint32_t indexCount;     // StartIndex and BaseVertex are 0
    std::uint32_t topology;       // D3D11_PRIMITIVE_TOPOLOGY, 0 if unknown
    std::uint32_t firstStream;    // into D2RWStaticWorld::streams
    std::uint32_t streamCount;
};
static_assert(sizeof(D2RWStaticDraw) == 56, "D2RWStaticDraw layout");

struct D2RWStaticWorld {
    std::uint32_t version;  // 2
    std::uint32_t worldGeneration;  // same counter as the snapshot's
    void* world;
    void* worldModel;
    void* instanceBuffer;       // ID3D11Buffer*, 48-byte records (3x4 float world matrix)
    std::uint32_t instanceCount;
    std::uint32_t instanceStride;  // 0x30
    void* instanceIndexBuffer;  // the game's per-frame visible list; RT can ignore it
    void* splineBuffer;         // ID3D11Buffer*, 24-byte splineInfos
    void* windBuffer;           // ID3D11Buffer* (vegetation)
    std::uint32_t drawCount;
    std::uint32_t surfaceCount;
    const D2RWStaticDraw* draws;
    const void* surfaceInfos;   // the engine's array, 0x50 bytes each
    volatile std::uint32_t sequence;  // odd while being written
    std::uint32_t streamCount;  // entries in streams (per-draw slices)
    void* indexBuffer;          // ID3D11Buffer*, shared by every draw
    const D2RWStaticStream* streams;
};

constexpr std::uint32_t kStaticWorldVersion = 2;
constexpr std::size_t kWorldStaticModelOffset = 0x20518;

std::atomic<bool> g_staticWorldRequested{false};
D2RWStaticWorld g_staticWorld{};
const void* StaticWorldInstanceBuffer() { return g_staticWorld.instanceBuffer; }
std::vector<D2RWStaticDraw> g_staticDraws;
void CollectStaticWorldMaterials(std::unordered_set<const void*>& materials) {
    for (const D2RWStaticDraw& draw : g_staticDraws) {
        if (draw.material != nullptr) {
            materials.insert(draw.material);
        }
    }
}

// Export log, once per static world: the parameter blocks of a few wind
// materials (needsWind), to name the vegetation inputs the shaders read.
void LogWindMaterials() {
    static const void* loggedWorld = nullptr;
    if (g_staticDraws.empty() || g_staticDraws.data() == loggedWorld) {
        return;
    }
    loggedWorld = g_staticDraws.data();
    std::vector<const void*> seen;
    for (const D2RWStaticDraw& draw : g_staticDraws) {
        if ((draw.flags & kStaticDrawWind) == 0 || draw.material == nullptr ||
            std::find(seen.begin(), seen.end(), draw.material) != seen.end()) {
            continue;
        }
        seen.push_back(draw.material);
        const auto* material = static_cast<const unsigned char*>(draw.material);
        const unsigned char* block = material + 0x70;
        const auto* values = ReadAt<const float*>(block, 0x0);
        const auto* indices = ReadAt<const std::uint16_t*>(block, 0x10);
        const std::uint32_t count = std::min<std::uint32_t>(ReadAt<std::uint32_t>(block, 0x18) & 0xFFFFFF, 256);
        const char* name = ReadMaterialName(material);
        Log("RenderWorldExport wind material %s: %u parameters, flags 0x%08X.",
            name != nullptr ? name : "-", count, ReadMaterialFlags(material));
        if (values != nullptr && indices != nullptr) {
            LogParmBlock("wind material parms", indices, values, count);
        }
        if (seen.size() >= 3) {
            break;
        }
    }
}
std::vector<D2RWStaticStream> g_staticStreams;
void* g_staticWorldModelSeen = nullptr;
std::uint32_t g_staticWorldGenerationSeen = 0;

// Flush thread, after the snapshot is built for the game's own world.
void BuildStaticWorldExport(void* world) {
    if (g_layout != &kSteamLayout ||
        !(g_renderWorldExportLog || g_staticWorldRequested.load(std::memory_order_acquire))) {
        return;
    }
    const auto* worldModel =
        ReadAt<const unsigned char*>(static_cast<const unsigned char*>(world),
                                     kWorldStaticModelOffset);
    const std::uint32_t generation = g_rwSnapshot.worldGeneration;
    if (worldModel == g_staticWorldModelSeen && generation == g_staticWorldGenerationSeen &&
        g_staticWorld.version == kStaticWorldVersion) {
        return;
    }
    g_staticWorld.sequence = g_staticWorld.sequence + 1;  // odd: writing
    MemoryBarrier();
    g_staticWorldModelSeen = const_cast<unsigned char*>(worldModel);
    g_staticWorldGenerationSeen = generation;
    g_staticDraws.clear();
    g_staticStreams.clear();
    D2RWStaticWorld next{};
    next.version = kStaticWorldVersion;
    next.worldGeneration = generation;
    next.world = world;
    next.worldModel = const_cast<unsigned char*>(worldModel);
    if (worldModel != nullptr) {
        // The arkBuffers are embedded at +0xC0 (instance), +0x100 (spline),
        // +0x140 (instance index) and +0x188 (wind); each starts with its
        // ID3D11Buffer*. The instance view at +0xF8 is a separate 0x28-byte
        // arkBufferView whose +0 must be the arkBuffer at +0xC0.
        const auto* instanceView = ReadAt<const unsigned char*>(worldModel, 0xF8);
        const bool viewsAsRead = instanceView != nullptr &&
            ReadAt<const unsigned char*>(instanceView, 0) == worldModel + 0xC0;
        next.instanceBuffer = ReadAt<void*>(worldModel, 0xC0);
        next.instanceStride = ReadAt<std::uint32_t>(worldModel, 0xD0);
        next.instanceCount = ReadAt<std::uint32_t>(worldModel, 0xD4);
        next.splineBuffer = ReadAt<void*>(worldModel, 0x100);
        next.instanceIndexBuffer = ReadAt<void*>(worldModel, 0x140);
        next.windBuffer = ReadAt<void*>(worldModel, 0x188);
        const auto* surfaces = ReadAt<const unsigned char*>(worldModel, 0x218);
        const std::uint32_t surfaceCount = ReadAt<std::uint32_t>(worldModel, 0x220) & 0xFFFFFF;
        const auto* draws = ReadAt<const unsigned char*>(worldModel, 0x228);
        const std::uint32_t drawCount = ReadAt<std::uint32_t>(worldModel, 0x230) & 0xFFFFFF;
        next.surfaceInfos = surfaces;
        next.surfaceCount = surfaces != nullptr ? surfaceCount : 0;
        next.indexBuffer = ReadAt<void*>(worldModel, 0x88);
        const auto* worldStreams = ReadAt<const unsigned char*>(worldModel, 0x8);
        const std::uint32_t worldStreamCount =
            worldStreams != nullptr ? ReadAt<std::uint32_t>(worldModel, 0x10) & 0xFFFFFF : 0;
        // Topology table: u32 per surface topology index, D3D11 values 1..5.
        const auto* topologies =
            reinterpret_cast<const std::uint32_t*>(g_executableBase + 0x1B11318);
        if (draws != nullptr) {
            g_staticDraws.reserve(drawCount);
            for (std::uint32_t index = 0; index < drawCount; ++index) {
                const unsigned char* entry = draws + static_cast<std::size_t>(index) * 0x20;
                D2RWStaticDraw draw{};
                draw.firstInstance = ReadAt<std::uint32_t>(entry, 0x0);
                draw.endInstance = ReadAt<std::uint32_t>(entry, 0x4);
                draw.surfaceIndex = ReadAt<std::uint32_t>(entry, 0x8);
                if ((ReadAt<std::uint32_t>(entry, 0x10) & 1) != 0) {
                    draw.flags |= kStaticDrawEngineFlag;
                }
                const auto* material = ReadAt<const unsigned char*>(entry, 0x18);
                draw.material = material;
                if (material == nullptr || (material[0x48] & 0x01) == 0) {
                    draw.flags |= kStaticDrawNoShadow;
                }
                if (material != nullptr && (material[0x48] & 0x40) != 0) {
                    draw.flags |= kStaticDrawWind | kStaticDrawAllStreams;
                }
                if (material != nullptr && (material[0x4B] & 0x10) != 0) {
                    draw.flags |= kStaticDrawAllStreams | kStaticDrawAlphaTest;
                }
                if (material != nullptr && (material[0x49] & 0x01) != 0) {
                    draw.flags |= kStaticDrawAllStreams;
                }
                const unsigned char* surface = draw.surfaceIndex < next.surfaceCount
                    ? surfaces + static_cast<std::size_t>(draw.surfaceIndex) * 0x50
                    : nullptr;
                draw.surfaceInfo = surface;
                std::uint32_t declId = 0xFF;
                if (surface != nullptr) {
                    const auto* decl = ReadAt<const unsigned char*>(surface, 0x30);
                    const std::uint16_t id =
                        decl != nullptr ? ReadAt<std::uint16_t>(decl, 0x12) : 0xFFFF;
                    if (id < std::size(kD2VertexDecls)) {
                        declId = id;
                    }
                }
                draw.flags |= declId << 16;
                if (surface != nullptr) {
                    draw.indexFormat = (surface[0x48] & 0x01) != 0 ? 57u : 42u;
                    draw.indexByteOffset = ReadAt<std::uint32_t>(surface, 0x38);
                    draw.indexCount = ReadAt<std::uint32_t>(surface, 0x40);
                    const std::uint32_t topologyIndex = ReadAt<std::uint32_t>(surface, 0x44);
                    draw.topology = topologyIndex < 5 ? topologies[topologyIndex] : 0;
                    // Per-stream byte offsets (idList at +0x0) and strides (+0x18).
                    const auto* offsets = ReadAt<const std::uint32_t*>(surface, 0x0);
                    const std::uint32_t offsetCount = ReadAt<std::uint32_t>(surface, 0x8) & 0xFFFFFF;
                    const auto* strides = ReadAt<const std::uint32_t*>(surface, 0x18);
                    const std::uint32_t strideCount = ReadAt<std::uint32_t>(surface, 0x20) & 0xFFFFFF;
                    // Every stream, as the color passes bind them (stream i
                    // to IA slot i); depth passes bind only stream 0 unless
                    // kStaticDrawAllStreams.
                    std::uint32_t streams = worldStreamCount;
                    if (offsets == nullptr || strides == nullptr) {
                        streams = 0;
                    }
                    streams = std::min({streams, offsetCount, strideCount});
                    draw.firstStream = static_cast<std::uint32_t>(g_staticStreams.size());
                    draw.streamCount = streams;
                    for (std::uint32_t stream = 0; stream < streams; ++stream) {
                        g_staticStreams.push_back(
                            {ReadAt<void*>(worldStreams, static_cast<std::size_t>(stream) * 0x38),
                             offsets[stream], strides[stream]});
                    }
                }
                g_staticDraws.push_back(draw);
            }
        }
        next.streamCount = static_cast<std::uint32_t>(g_staticStreams.size());
        next.streams = g_staticStreams.data();
        next.drawCount = static_cast<std::uint32_t>(g_staticDraws.size());
        next.draws = g_staticDraws.data();
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 32) {
            Log("StaticWorldExport: generation %u world model %p, %u instances (stride %u), "
                "%u draws, %u surfaces; ID3D11Buffers instance %p index %p spline %p wind %p%s.",
                generation, worldModel, next.instanceCount, next.instanceStride, next.drawCount,
                next.surfaceCount, next.instanceBuffer, next.instanceIndexBuffer,
                next.splineBuffer, next.windBuffer,
                viewsAsRead ? "" : "; ERROR: the view at +0xF8 does not lead to the arkBuffer at +0xC0");
            if (g_renderWorldExportLog) {
                // All four should share the ID3D11Buffer vtable.
                const auto vtableOf = [](const void* object) {
                    return object != nullptr ? *static_cast<void* const*>(object) : nullptr;
                };
                Log("StaticWorldExport vtables: instance %p index %p spline %p wind %p; "
                    "geometry index buffer %p stream0 %p.",
                    vtableOf(next.instanceBuffer), vtableOf(next.instanceIndexBuffer),
                    vtableOf(next.splineBuffer), vtableOf(next.windBuffer),
                    vtableOf(next.indexBuffer),
                    vtableOf(next.streamCount != 0 ? g_staticStreams[0].buffer : nullptr));
                std::uint32_t noShadow = 0;
                std::uint32_t wind = 0;
                std::uint32_t declCounts[std::size(kD2VertexDecls) + 1]{};
                std::uint32_t windDeclCounts[std::size(kD2VertexDecls) + 1]{};
                std::uint32_t streamMismatch = 0;
                for (const D2RWStaticDraw& draw : g_staticDraws) {
                    noShadow += (draw.flags & kStaticDrawNoShadow) != 0;
                    wind += (draw.flags & kStaticDrawWind) != 0;
                    const std::uint32_t declId = (draw.flags >> 16) & 0xFF;
                    const std::size_t slot =
                        declId < std::size(kD2VertexDecls) ? declId : std::size(kD2VertexDecls);
                    ++declCounts[slot];
                    if ((draw.flags & kStaticDrawWind) != 0) {
                        ++windDeclCounts[slot];
                    }
                    // Every decl element must sit in a bound stream slot.
                    if (slot < std::size(kD2VertexDecls)) {
                        const D2RWVertexDecl& decl = kD2VertexDecls[slot];
                        for (std::uint32_t e = 0; e < decl.elementCount; ++e) {
                            if (decl.elements[e].inputSlot >= draw.streamCount) {
                                ++streamMismatch;
                                break;
                            }
                        }
                    }
                }
                char declText[256]{};
                std::size_t used = 0;
                for (std::size_t d = 0; d < std::size(declCounts) && used < sizeof(declText); ++d) {
                    if (declCounts[d] != 0) {
                        const int written = sprintf_s(declText + used, sizeof(declText) - used,
                                                      " %s%zu:%u(wind %u)",
                                                      d == std::size(kD2VertexDecls) ? "unknown" : "",
                                                      d == std::size(kD2VertexDecls) ? 0 : d,
                                                      declCounts[d], windDeclCounts[d]);
                        used += written > 0 ? static_cast<std::size_t>(written) : 0;
                    }
                }
                Log("StaticWorldExport vertex decls per draw:%s; draws whose decl needs an "
                    "unbound stream %u.", declText, streamMismatch);
                Log("StaticWorldExport: %u vertex streams in the world, %u stream slices, "
                    "%u draws that cast no shadow, %u wind draws.", worldStreamCount,
                    next.streamCount, noShadow, wind);
                for (std::size_t index = 0; index < g_staticDraws.size() && index < 4; ++index) {
                    const D2RWStaticDraw& draw = g_staticDraws[index];
                    Log("StaticWorldExport draw %zu: instances [%u, %u) surface %u flags %X "
                        "material %p; index fmt %u offset %u count %u topology %u; streams %u "
                        "(first stride %u offset %u).",
                        index, draw.firstInstance, draw.endInstance, draw.surfaceIndex,
                        draw.flags, draw.material, draw.indexFormat, draw.indexByteOffset,
                        draw.indexCount, draw.topology, draw.streamCount,
                        draw.streamCount != 0 ? g_staticStreams[draw.firstStream].stride : 0,
                        draw.streamCount != 0 ? g_staticStreams[draw.firstStream].byteOffset : 0);
                }
            }
        }
    }
    next.sequence = g_staticWorld.sequence;
    g_staticWorld = next;
    MemoryBarrier();
    g_staticWorld.sequence = g_staticWorld.sequence + 1;  // even: stable
}

const D2RWStaticWorld* GetStaticWorld(std::uint32_t wantVersion) {
    if (wantVersion != kStaticWorldVersion || !g_renderWorldExportEnabled ||
        !g_sourceLevelInstalled || g_layout != &kSteamLayout) {
        return nullptr;
    }
    g_staticWorldRequested.store(true, std::memory_order_release);
    g_renderWorldExportRequested.store(true, std::memory_order_release);  // built with it
    return g_staticWorld.version == kStaticWorldVersion ? &g_staticWorld : nullptr;
}

const D2RWSnapshot* GetRenderWorldSnapshot(std::uint32_t wantVersion) {
    if ((wantVersion != kRenderWorldExportVersion && wantVersion != 4) ||
        !g_renderWorldExportEnabled ||
        !g_sourceLevelInstalled) {
        return nullptr;
    }
    g_renderWorldExportRequested.store(true, std::memory_order_release);
    return g_rwSnapshot.version == kRenderWorldExportVersion ? &g_rwSnapshot : nullptr;
}


extern "C" void __fastcall HookRenderWorldFlush(void* world, std::uintptr_t argument) {
    if (g_sourceFlushInProgress.exchange(true, std::memory_order_acq_rel)) {
        // Nested or concurrent flush: the track table is single-threaded.
        g_originalRenderWorldFlush(world, argument);
        return;
    }
    TryAutoContinueLoadScreen();
    AppendQueuedLoadCommands();
    NoteViewFlush();
    if (g_flushHookOnly) {
        g_originalRenderWorldFlush(world, argument);
        g_sourceFlushInProgress.store(false, std::memory_order_release);
        return;
    }
    D2_FRAME("FPS-fix flush");
    D2_ZONE_BEGIN(zFlush, "FPS-fix flush hook");
    const std::uint64_t start = ReadPerformanceCounter();
    g_sourceFlushThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
    PresentationContext context{};
    const bool hasContext = ReadPresentationContext(context);

    D2_ZONE_BEGIN(zEngine, "engine render-world flush");
    const std::uint64_t engineStart = ReadPerformanceCounter();
    g_originalRenderWorldFlush(world, argument);
    const std::uint64_t engineEnd = ReadPerformanceCounter();
    D2_ZONE_END(zEngine);
    const bool worldFreed = PurgeFreedModels();
    if (hasContext) {
        g_sourceLastFlushSerial.store(context.serial, std::memory_order_release);
    }

    ++g_sourceCounters.flushCalls;
    if (hasContext) {
        if (!(context.simulationTime <= g_sourceLastFlushSimulationTime + kTimeEpsilon)) {
            ++g_sourceCounters.flushesWithTick;
        }
        g_sourceLastFlushSimulationTime = context.simulationTime;
    }

    const bool worldRestarted = NoteSourceWorldFlush(world) || worldFreed;
    if (worldRestarted) {
        HandleSourceWorldChange(world);
    }
    bool overflowed = false;
    g_sourceDirtyScratch.clear();
    CollectSourceDirtyModels(world, g_sourceDirtyScratch, overflowed);
    g_sourceCounters.uniqueDirty += g_sourceDirtyScratch.size();
    if (g_sourceLevelWrites) {
        D2_ZONE_BEGIN(zTracks, "source-level tracks");
        ProcessSourceLevelTracks(world, context, hasContext, g_sourceDirtyScratch);
        D2_ZONE_END(zTracks);
    }
    D2_ZONE_BEGIN(zExport, "render-world export");
    BuildRenderWorldExport(world, worldRestarted, context, hasContext, g_sourceDirtyScratch);
    D2_ZONE_END(zExport);
    g_sourceDirtyScratch.clear();

    const std::uint64_t end = ReadPerformanceCounter();
    g_sourceCounters.flushEngineTicks += engineEnd - engineStart;
    g_sourceCounters.flushPluginTicks +=
        (end - start) - (engineEnd - engineStart);
    if (g_enableInterpolationAbProbe) {
        g_abSourceFlushTicks.fetch_add(end - start, std::memory_order_relaxed);
        g_abSourceFlushOriginalTicks.fetch_add(engineEnd - engineStart,
                                               std::memory_order_relaxed);
    }
    MaybeLogSourceLevelDiagnostics(hasContext ? context.serial
                                              : g_presentationSerial.load(
                                                    std::memory_order_acquire));
    D2_ZONE_END(zFlush);
    // Covers the engine flush and the matrix writes that follow it.
    g_sourceFlushInProgress.store(false, std::memory_order_release);
}

bool ReplaceVtableSlot(std::uintptr_t slotAddress, std::uintptr_t expected,
                       const void* replacement) {
    auto* slot = reinterpret_cast<volatile LONG64*>(slotAddress);
    DWORD oldProtection = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(slotAddress), sizeof(std::uintptr_t),
                        PAGE_READWRITE, &oldProtection)) {
        return false;
    }
    const LONG64 previous = InterlockedCompareExchange64(
        slot, static_cast<LONG64>(reinterpret_cast<std::uintptr_t>(replacement)),
        static_cast<LONG64>(expected));
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(slotAddress), sizeof(std::uintptr_t),
                   oldProtection, &ignored);
    return static_cast<std::uintptr_t>(previous) == expected;
}

bool InstallSourceLevelHooks() {
    if (!g_sourceLevelTransforms) {
        Log("Source-level transforms are disabled by configuration.");
        return false;
    }
    const GameBuildLayout& layout = *g_layout;
    if (!layout.sourceLevelSupported) {
        return false;
    }
    // Stored engine pointers are only safe with the engine's own lifetime
    // signals; there is no timer fallback.
    if (!InstallModelLifetimeHooks()) {
        Log("Model lifetime hooks are unavailable; source-level transforms were not "
            "installed.");
        return false;
    }
    const std::uintptr_t flushTarget = g_executableBase + layout.renderWorldFlushRva;
    const std::uintptr_t markDirtyTarget = g_executableBase + layout.renderModelMarkDirtyRva;
    const std::uintptr_t flushSlot =
        g_executableBase + layout.renderWorldVtable.rva + layout.renderWorldFlushSlot;
    const std::array<std::uintptr_t, 2> markDirtySlots = {
        g_executableBase + layout.renderModelStaticVtable.rva +
            layout.renderModelMarkDirtySlot,
        g_executableBase + layout.skinnedModelVtable.rva + layout.renderModelMarkDirtySlot,
    };
    if (memcmp(reinterpret_cast<const void*>(flushTarget),
               layout.renderWorldFlushBytes.data(),
               layout.renderWorldFlushBytes.size()) != 0 ||
        memcmp(reinterpret_cast<const void*>(markDirtyTarget),
               layout.renderModelMarkDirtyBytes.data(),
               layout.renderModelMarkDirtyBytes.size()) != 0) {
        Log("Source-level hook entry bytes changed after preflight; source-level "
            "transforms were not installed.");
        return false;
    }

    if (g_flushHookOnly) {
        g_originalRenderWorldFlush = reinterpret_cast<RenderWorldFlushFn>(flushTarget);
        if (!ReplaceVtableSlot(flushSlot, flushTarget,
                               reinterpret_cast<const void*>(&HookRenderWorldFlush))) {
            g_autoContinueLoadScreen = false;
            Log("Unable to replace the render-world flush vtable slot; "
                "AutoContinueLoadScreen was not installed.");
            return false;
        }
        Log("Installed the render-world flush hook for AutoContinueLoadScreen only "
            "(source-level transforms are off).");
        return true;
    }
    g_sourceDirty.reserve(kSourceDirtyCapacity);
    g_sourceDirtyScratch.reserve(kSourceDirtyCapacity);
    g_sourceDirtyDeferred.reserve(kSourceDirtyCapacity);
    g_sourceDirtyPending.reserve(kSourceDirtyCapacity);
    g_originalRenderWorldFlush = reinterpret_cast<RenderWorldFlushFn>(flushTarget);
    g_originalRenderModelMarkDirty =
        reinterpret_cast<RenderModelMarkDirtyFn>(markDirtyTarget);

    std::size_t patched = 0;
    for (; patched < markDirtySlots.size(); ++patched) {
        if (!ReplaceVtableSlot(markDirtySlots[patched], markDirtyTarget,
                               reinterpret_cast<const void*>(&HookRenderModelMarkDirty))) {
            break;
        }
    }
    if (patched != markDirtySlots.size()) {
        for (std::size_t index = 0; index < patched; ++index) {
            ReplaceVtableSlot(markDirtySlots[index],
                              reinterpret_cast<std::uintptr_t>(&HookRenderModelMarkDirty),
                              reinterpret_cast<const void*>(markDirtyTarget));
        }
        Log("Unable to replace the render-model MarkDirty vtable slots; "
            "source-level transforms were not installed.");
        return false;
    }
    if (&layout == &kSteamLayout) {
        const std::uintptr_t rebuildTarget = g_executableBase + kSteamSkinnedSurfaceRebuildRva;
        g_originalSkinnedSurfaceRebuild =
            reinterpret_cast<SkinnedSurfaceRebuildFn>(rebuildTarget);
        g_skinnedSurfaceRebuildHooked = ReplaceVtableSlot(
            g_executableBase + layout.skinnedModelVtable.rva + kSkinnedSurfaceRebuildSlot,
            rebuildTarget, reinterpret_cast<const void*>(&HookSkinnedSurfaceRebuild));
        if (!g_skinnedSurfaceRebuildHooked) {
            Log("Skinned surface rebuild slot (vtbl+0xB8) is not 0x25ED30; the "
                "render-world export walks every skinned model each build.");
        }
    }
    // Writes are enabled before the flush slot goes live so the first flush
    // already sees a consistent configuration.
    g_sourceLevelInstalled = true;
    if (!ReplaceVtableSlot(flushSlot, flushTarget,
                           reinterpret_cast<const void*>(&HookRenderWorldFlush))) {
        g_sourceLevelInstalled = false;
        for (std::uintptr_t slot : markDirtySlots) {
            ReplaceVtableSlot(slot,
                              reinterpret_cast<std::uintptr_t>(&HookRenderModelMarkDirty),
                              reinterpret_cast<const void*>(markDirtyTarget));
        }
        Log("Unable to replace the render-world flush vtable slot; source-level "
            "transforms were not installed.");
        return false;
    }

    // Diagnostic-only: parts are covered through their own static slot.
    const std::uintptr_t assemblyTarget = g_executableBase + layout.assemblyMarkDirtyRva;
    const std::uintptr_t assemblySlot = g_executableBase + layout.assemblyVtable.rva +
                                        layout.renderModelMarkDirtySlot;
    g_originalAssemblyMarkDirty = reinterpret_cast<RenderModelMarkDirtyFn>(assemblyTarget);
    if (memcmp(reinterpret_cast<const void*>(assemblyTarget),
               layout.assemblyMarkDirtyBytes.data(),
               layout.assemblyMarkDirtyBytes.size()) != 0 ||
        !ReplaceVtableSlot(assemblySlot, assemblyTarget,
                           reinterpret_cast<const void*>(&HookAssemblyMarkDirty))) {
        Log("Assembly MarkDirty diagnostics were not installed; assembly parts "
            "remain covered through the static render-model slot.");
    }

    Log("Installed source-level transform hooks: render-world flush slot RVA 0x%llX "
        "(target 0x%llX) and render-model MarkDirty slots RVA 0x%llX/0x%llX "
        "(target 0x%llX); writes=%s. %s",
        static_cast<unsigned long long>(layout.renderWorldVtable.rva +
                                        layout.renderWorldFlushSlot),
        static_cast<unsigned long long>(layout.renderWorldFlushRva),
        static_cast<unsigned long long>(layout.renderModelStaticVtable.rva +
                                        layout.renderModelMarkDirtySlot),
        static_cast<unsigned long long>(layout.skinnedModelVtable.rva +
                                        layout.renderModelMarkDirtySlot),
        static_cast<unsigned long long>(layout.renderModelMarkDirtyRva),
        g_sourceLevelWrites ? "on (per-draw world transforms are skipped)"
                            : "off (logging only)",
        g_sourceLevelWrites && !(g_interpolateWorldTransforms ||
                                 g_interpolateCinematicTransforms)
            ? "WorldTransforms/CinematicTransforms are both 0, so no model is "
              "eligible for source-level writes."
            : "");
    return true;
}


// ---------------------------------------------------------------------------
// Diagnostics overlay (Diagnostics/Overlay). The retail engine's debug text is
// compiled out (its DrawString only parses color codes), so the status lines
// are drawn with Direct3D 11 right before the game presents: the
// IDXGISwapChain::Present vtable slot is replaced, and each frame the lines are
// drawn into the back buffer under a private device-context state
// (SwapDeviceContextState), so none of the game's pipeline state is touched.
// The font atlas is rendered once from Consolas with GDI.
// ---------------------------------------------------------------------------

constexpr std::size_t kSwapChainPresentSlot = 8;
constexpr std::size_t kSwapChainPresent1Slot = 22;
constexpr int kOverlayFirstChar = 32;
constexpr int kOverlayCharCount = 96;  // 32..127; 127 is a solid cell
constexpr int kOverlayAtlasColumns = 16;
constexpr int kOverlayAtlasRows = kOverlayCharCount / kOverlayAtlasColumns;
constexpr UINT kOverlayMaxVertices = 6 * 1024;

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT,
                                               const DXGI_PRESENT_PARAMETERS*);
using D3D11CreateDeviceAndSwapChainFn = decltype(&D3D11CreateDeviceAndSwapChain);
using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*,
                                      LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

PresentFn g_originalPresent = nullptr;
Present1Fn g_originalPresent1 = nullptr;

struct OverlayVertex {
    float x, y, u, v;
    std::uint32_t color;
};

struct OverlayFont {
    ID3D11ShaderResourceView* atlas = nullptr;
    int pixelHeight = 0;
    int cellWidth = 0;
    int cellHeight = 0;
};

// DevGUI draws with the engine's 48-pixel courier font at a scale; each scale
// used gets its own Courier New atlas at the matching pixel height.
constexpr std::size_t kDevGuiFontSlots = 4;

struct OverlayRenderer {
    bool failed = false;
    bool ready = false;
    IDXGISwapChain* swapChain = nullptr;  // not owned; the one being drawn on
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext1* context = nullptr;
    ID3DDeviceContextState* state = nullptr;
    ID3D11VertexShader* vertexShader = nullptr;
    ID3D11PixelShader* pixelShader = nullptr;
    ID3D11InputLayout* inputLayout = nullptr;
    ID3D11Buffer* vertexBuffer = nullptr;
    std::array<OverlayFont, kDevGuiFontSlots> devGuiFonts{};
    ID3D11SamplerState* sampler = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11RasterizerState* rasterizer = nullptr;
    ID3D11DepthStencilState* depth = nullptr;
    std::uint64_t frames = 0;
    std::uint64_t lastBoundPresent = 0;
    bool targetFailureLogged = false;
};

OverlayRenderer g_overlayRenderer;

struct OverlayStatistics {
    bool initialized = false;
    std::uint64_t lastCounter = 0;
    std::uint64_t lastSerial = 0;
    InterpolationAbCounterSnapshot lastCounters{};
    double fps = 0.0;
    double modelMs = 0.0;
    double poseMs = 0.0;
    double flushMs = 0.0;
    double writesPerFrame = 0.0;
};

OverlayStatistics g_overlayStatistics;

void UpdateOverlayStatistics() {
    OverlayStatistics& stats = g_overlayStatistics;
    const std::uint64_t now = ReadPerformanceCounter();
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const std::uint64_t serial = g_presentationSerial.load(std::memory_order_acquire);
    if (!stats.initialized) {
        stats.initialized = true;
        stats.lastCounter = now;
        stats.lastSerial = serial;
        stats.lastCounters = CaptureInterpolationAbCounters();
        return;
    }
    const double seconds = static_cast<double>(now - stats.lastCounter) /
                           static_cast<double>(frequency.QuadPart);
    if (seconds < 0.5) {
        return;
    }
    const InterpolationAbCounterSnapshot counters = CaptureInterpolationAbCounters();
    const double frames = static_cast<double>(CounterDelta(serial, stats.lastSerial));
    const double ticksPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;
    const auto perFrameMs = [&](std::uint64_t total, std::uint64_t engine,
                                std::uint64_t totalBefore, std::uint64_t engineBefore) {
        if (!(frames > 0.0)) {
            return 0.0;
        }
        const double plugin =
            static_cast<double>(CounterDelta(total, totalBefore)) -
            static_cast<double>(CounterDelta(engine, engineBefore));
        return std::max(0.0, plugin) / ticksPerMs / frames;
    };
    stats.fps = frames / seconds;
    stats.modelMs = perFrameMs(counters.renderModelHookTicks,
                               counters.renderModelOriginalTicks,
                               stats.lastCounters.renderModelHookTicks,
                               stats.lastCounters.renderModelOriginalTicks);
    stats.poseMs = perFrameMs(counters.skeletalHookTicks, counters.skeletalOriginalTicks,
                              stats.lastCounters.skeletalHookTicks,
                              stats.lastCounters.skeletalOriginalTicks);
    stats.flushMs = perFrameMs(counters.sourceFlushTicks, counters.sourceFlushOriginalTicks,
                               stats.lastCounters.sourceFlushTicks,
                               stats.lastCounters.sourceFlushOriginalTicks);
    stats.writesPerFrame = frames > 0.0
        ? static_cast<double>(CounterDelta(counters.sourceWrites,
                                           stats.lastCounters.sourceWrites)) / frames
        : 0.0;
    stats.lastCounter = now;
    stats.lastSerial = serial;
    stats.lastCounters = counters;
}

template <typename T>
void ReleaseOverlayObject(T*& object) {
    if (object != nullptr) {
        object->Release();
        object = nullptr;
    }
}

void ReleaseOverlayRenderer(OverlayRenderer& renderer) {
    ReleaseOverlayObject(renderer.depth);
    ReleaseOverlayObject(renderer.rasterizer);
    ReleaseOverlayObject(renderer.blend);
    ReleaseOverlayObject(renderer.sampler);
    for (OverlayFont& font : renderer.devGuiFonts) {
        ReleaseOverlayObject(font.atlas);
        font = OverlayFont{};
    }
    ReleaseOverlayObject(renderer.vertexBuffer);
    ReleaseOverlayObject(renderer.inputLayout);
    ReleaseOverlayObject(renderer.pixelShader);
    ReleaseOverlayObject(renderer.vertexShader);
    ReleaseOverlayObject(renderer.state);
    ReleaseOverlayObject(renderer.context);
    ReleaseOverlayObject(renderer.device);
    renderer.ready = false;
}

constexpr char kOverlayShaderSource[] = R"(
struct VertexInput { float2 position : POSITION; float2 uv : TEXCOORD; float4 color : COLOR; };
struct PixelInput { float4 position : SV_Position; float2 uv : TEXCOORD; float4 color : COLOR; };
PixelInput VSMain(VertexInput input) {
    PixelInput output;
    output.position = float4(input.position, 0.0, 1.0);
    output.uv = input.uv;
    output.color = input.color;
    return output;
}
Texture2D fontTexture : register(t0);
SamplerState fontSampler : register(s0);
float4 PSMain(PixelInput input) : SV_Target {
    return float4(input.color.rgb, input.color.a * fontTexture.Sample(fontSampler, input.uv).r);
}
)";

// Renders characters 32..126 of a monospaced font into an R8 atlas; cell 127
// is filled solid for background quads.
bool CreateOverlayFontAtlas(ID3D11Device* device, const wchar_t* face, int weight,
                            int pixelHeight, OverlayFont& output) {
    HDC dc = CreateCompatibleDC(nullptr);
    if (dc == nullptr) {
        return false;
    }
    HFONT font = CreateFontW(-pixelHeight, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, face);
    HGDIOBJ previousFont = SelectObject(dc, font);
    SIZE glyph{};
    GetTextExtentPoint32W(dc, L"M", 1, &glyph);
    output.pixelHeight = pixelHeight;
    output.cellWidth = std::max(1, static_cast<int>(glyph.cx));
    output.cellHeight = std::max(1, static_cast<int>(glyph.cy));
    const int width = output.cellWidth * kOverlayAtlasColumns;
    const int height = output.cellHeight * kOverlayAtlasRows;

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool created = false;
    if (bitmap != nullptr && bits != nullptr) {
        HGDIOBJ previousBitmap = SelectObject(dc, bitmap);
        memset(bits, 0, static_cast<std::size_t>(width) * height * 4);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        for (int index = 0; index < kOverlayCharCount - 1; ++index) {
            const char character = static_cast<char>(kOverlayFirstChar + index);
            TextOutA(dc, (index % kOverlayAtlasColumns) * output.cellWidth,
                     (index / kOverlayAtlasColumns) * output.cellHeight, &character, 1);
        }
        GdiFlush();
        std::vector<unsigned char> alpha(static_cast<std::size_t>(width) * height);
        const auto* pixels = static_cast<const std::uint32_t*>(bits);
        for (std::size_t pixel = 0; pixel < alpha.size(); ++pixel) {
            alpha[pixel] = static_cast<unsigned char>((pixels[pixel] >> 16) & 0xFF);
        }
        const int solid = kOverlayCharCount - 1;
        for (int y = 0; y < output.cellHeight; ++y) {
            for (int x = 0; x < output.cellWidth; ++x) {
                alpha[static_cast<std::size_t>((solid / kOverlayAtlasColumns) *
                                               output.cellHeight + y) * width +
                      (solid % kOverlayAtlasColumns) * output.cellWidth + x] = 0xFF;
            }
        }
        SelectObject(dc, previousBitmap);

        D3D11_TEXTURE2D_DESC description{};
        description.Width = static_cast<UINT>(width);
        description.Height = static_cast<UINT>(height);
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = DXGI_FORMAT_R8_UNORM;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_IMMUTABLE;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data{};
        data.pSysMem = alpha.data();
        data.SysMemPitch = static_cast<UINT>(width);
        ID3D11Texture2D* texture = nullptr;
        if (SUCCEEDED(device->CreateTexture2D(&description, &data, &texture))) {
            created = SUCCEEDED(device->CreateShaderResourceView(
                texture, nullptr, &output.atlas));
            texture->Release();
        }
    }
    if (bitmap != nullptr) {
        DeleteObject(bitmap);
    }
    SelectObject(dc, previousFont);
    DeleteObject(font);
    DeleteDC(dc);
    return created;
}

bool InitializeOverlayRenderer(OverlayRenderer& renderer, IDXGISwapChain* swapChain) {
    DXGI_SWAP_CHAIN_DESC swapDescription{};
    ID3D11Device* device = nullptr;
    if (FAILED(swapChain->GetDesc(&swapDescription)) ||
        FAILED(swapChain->GetDevice(__uuidof(ID3D11Device),
                                    reinterpret_cast<void**>(&device)))) {
        Log("Diagnostics overlay: the presenting swap chain has no D3D11 device; the "
            "overlay is off.");
        return false;
    }
    renderer.device = device;
    ID3D11DeviceContext* immediate = nullptr;
    device->GetImmediateContext(&immediate);
    const HRESULT contextResult = immediate->QueryInterface(
        __uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&renderer.context));
    immediate->Release();
    const D3D_FEATURE_LEVEL level = device->GetFeatureLevel();
    ID3D11Device1* device1 = nullptr;
    if (FAILED(contextResult) ||
        FAILED(device->QueryInterface(__uuidof(ID3D11Device1),
                                      reinterpret_cast<void**>(&device1)))) {
        Log("Diagnostics overlay: D3D11.1 is unavailable; the overlay is off.");
        return false;
    }
    const HRESULT stateResult = device1->CreateDeviceContextState(
        0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr,
        &renderer.state);
    device1->Release();
    if (FAILED(stateResult)) {
        Log("Diagnostics overlay: CreateDeviceContextState failed (0x%08lX); the overlay "
            "is off.", static_cast<unsigned long>(stateResult));
        return false;
    }

    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    const auto compile = compiler != nullptr
        ? reinterpret_cast<D3DCompileFn>(GetProcAddress(compiler, "D3DCompile"))
        : nullptr;
    if (compile == nullptr) {
        Log("Diagnostics overlay: d3dcompiler_47.dll is unavailable; the overlay is off.");
        return false;
    }
    ID3DBlob* vertexCode = nullptr;
    ID3DBlob* pixelCode = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT result = compile(kOverlayShaderSource, sizeof(kOverlayShaderSource) - 1,
                             "overlay", nullptr, nullptr, "VSMain", "vs_4_0", 0, 0,
                             &vertexCode, &errors);
    ReleaseOverlayObject(errors);
    if (SUCCEEDED(result)) {
        result = compile(kOverlayShaderSource, sizeof(kOverlayShaderSource) - 1, "overlay",
                         nullptr, nullptr, "PSMain", "ps_4_0", 0, 0, &pixelCode, &errors);
        ReleaseOverlayObject(errors);
    }
    bool ok = SUCCEEDED(result);
    if (ok) {
        static const D3D11_INPUT_ELEMENT_DESC elements[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        ok = SUCCEEDED(device->CreateVertexShader(vertexCode->GetBufferPointer(),
                                                  vertexCode->GetBufferSize(), nullptr,
                                                  &renderer.vertexShader)) &&
             SUCCEEDED(device->CreatePixelShader(pixelCode->GetBufferPointer(),
                                                 pixelCode->GetBufferSize(), nullptr,
                                                 &renderer.pixelShader)) &&
             SUCCEEDED(device->CreateInputLayout(elements, 3,
                                                 vertexCode->GetBufferPointer(),
                                                 vertexCode->GetBufferSize(),
                                                 &renderer.inputLayout));
    }
    ReleaseOverlayObject(vertexCode);
    ReleaseOverlayObject(pixelCode);
    if (!ok) {
        Log("Diagnostics overlay: shader setup failed; the overlay is off.");
        return false;
    }

    D3D11_BUFFER_DESC bufferDescription{};
    bufferDescription.ByteWidth = kOverlayMaxVertices * sizeof(OverlayVertex);
    bufferDescription.Usage = D3D11_USAGE_DYNAMIC;
    bufferDescription.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bufferDescription.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_SAMPLER_DESC samplerDescription{};
    samplerDescription.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samplerDescription.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDescription.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDescription.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samplerDescription.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BLEND_DESC blendDescription{};
    blendDescription.RenderTarget[0].BlendEnable = TRUE;
    blendDescription.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blendDescription.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blendDescription.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blendDescription.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blendDescription.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blendDescription.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blendDescription.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_RASTERIZER_DESC rasterizerDescription{};
    rasterizerDescription.FillMode = D3D11_FILL_SOLID;
    rasterizerDescription.CullMode = D3D11_CULL_NONE;
    rasterizerDescription.DepthClipEnable = TRUE;
    D3D11_DEPTH_STENCIL_DESC depthDescription{};
    depthDescription.DepthEnable = FALSE;
    depthDescription.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    depthDescription.DepthFunc = D3D11_COMPARISON_ALWAYS;
    ok = SUCCEEDED(device->CreateBuffer(&bufferDescription, nullptr,
                                        &renderer.vertexBuffer)) &&
         SUCCEEDED(device->CreateSamplerState(&samplerDescription, &renderer.sampler)) &&
         SUCCEEDED(device->CreateBlendState(&blendDescription, &renderer.blend)) &&
         SUCCEEDED(device->CreateRasterizerState(&rasterizerDescription,
                                                 &renderer.rasterizer)) &&
         SUCCEEDED(device->CreateDepthStencilState(&depthDescription, &renderer.depth));
    if (!ok) {
        Log("Diagnostics overlay: resource setup failed; the overlay is off.");
        return false;
    }
    renderer.swapChain = swapChain;
    renderer.ready = true;
    Log("Diagnostics overlay: bound to swap chain %p on device %p.",
        static_cast<void*>(swapChain), static_cast<void*>(device));
    Log("Diagnostics overlay: D3D11 renderer ready (back buffer %ux%u format %u).",
        swapDescription.BufferDesc.Width, swapDescription.BufferDesc.Height,
        static_cast<unsigned>(swapDescription.BufferDesc.Format));
    return true;
}

void AppendOverlayQuad(OverlayVertex* vertices, UINT& count, float x0, float y0, float x1,
                       float y1, float u0, float v0, float u1, float v1,
                       std::uint32_t color) {
    if (count + 6 > kOverlayMaxVertices) {
        return;
    }
    const OverlayVertex quad[6] = {
        {x0, y0, u0, v0, color}, {x1, y0, u1, v0, color}, {x0, y1, u0, v1, color},
        {x0, y1, u0, v1, color}, {x1, y0, u1, v0, color}, {x1, y1, u1, v1, color},
    };
    memcpy(vertices + count, quad, sizeof(quad));
    count += 6;
}


// DevGUI replay. The DevGUI pass (0x8989F0) runs once per game frame; while it
// runs, every string handed to DevGUI's text drawer is recorded with its
// position, scale, color and alignment, and when the pass returns the list is
// published for the Present hook, which draws it at the same coordinates.
struct DevGuiTextEntry {
    float x = 0.0f;
    float y = 0.0f;
    float scale = 0.0f;
    std::uint32_t color = 0;
    int alignment = 0;
    char text[128]{};
};

constexpr std::size_t kDevGuiMaxEntries = 1024;
SRWLOCK g_devGuiTextLock = SRWLOCK_INIT;
std::vector<DevGuiTextEntry> g_devGuiCapture;
std::vector<DevGuiTextEntry> g_devGuiPublished;
std::uint64_t g_devGuiPublishedCounter = 0;
thread_local bool g_inDevGuiPass = false;
bool g_devGuiBacking = true;

std::uint32_t PackOverlayColor(const float* color) {
    if (color == nullptr || !IsReadableMemoryCached(color, 4 * sizeof(float))) {
        return 0xFFFFFFFFu;
    }
    const auto channel = [](float value) {
        const float clamped = std::isfinite(value) ? std::min(1.0f, std::max(0.0f, value)) : 1.0f;
        return static_cast<std::uint32_t>(clamped * 255.0f + 0.5f);
    };
    return channel(color[0]) | (channel(color[1]) << 8) | (channel(color[2]) << 16) |
           (channel(color[3]) << 24);
}

void RecordDevGuiText(float x, float y, float scale, const float* color, const char* text,
                      int alignment) {
    if (!g_inDevGuiPass || text == nullptr || !IsReadableMemoryCached(text, 1)) {
        return;
    }
    DevGuiTextEntry entry{};
    entry.x = x;
    entry.y = y;
    entry.scale = scale;
    entry.color = PackOverlayColor(color);
    entry.alignment = alignment;
    std::size_t length = 0;
    for (const char* character = text;
         *character != '\0' && length + 1 < sizeof(entry.text) &&
         IsReadableMemoryCached(character + 1, 1);
         ++character) {
        if (*character == '^' && character[1] != '\0') {
            ++character;  // id color escape such as ^1
            continue;
        }
        entry.text[length++] = (*character >= 32 && *character < 127) ? *character : '?';
    }
    if (length == 0 || g_devGuiCapture.size() >= kDevGuiMaxEntries) {
        return;
    }
    g_devGuiCapture.push_back(entry);
}

void PublishDevGuiText() {
    AcquireSRWLockExclusive(&g_devGuiTextLock);
    g_devGuiPublished.swap(g_devGuiCapture);
    g_devGuiPublishedCounter = ReadPerformanceCounter();
    ReleaseSRWLockExclusive(&g_devGuiTextLock);
    g_devGuiCapture.clear();
}

void CopyPublishedDevGuiText(std::vector<DevGuiTextEntry>& output) {
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    AcquireSRWLockShared(&g_devGuiTextLock);
    // A stale list (the game view stopped running, e.g. a load screen) is dropped.
    if (ReadPerformanceCounter() - g_devGuiPublishedCounter <
        static_cast<std::uint64_t>(frequency.QuadPart / 2)) {
        output = g_devGuiPublished;
    }
    ReleaseSRWLockShared(&g_devGuiTextLock);
}

const OverlayFont* AcquireDevGuiFont(OverlayRenderer& renderer, float scale) {
    // The engine font is 48 pixels tall; DevGUI draws it at scale 0.25 (12 px).
    const int pixelHeight = std::max(8, std::min(64, static_cast<int>(48.0f * scale + 0.5f)));
    for (OverlayFont& font : renderer.devGuiFonts) {
        if (font.atlas != nullptr && font.pixelHeight == pixelHeight) {
            return &font;
        }
    }
    for (OverlayFont& font : renderer.devGuiFonts) {
        if (font.atlas == nullptr) {
            if (CreateOverlayFontAtlas(renderer.device, L"Courier New", FW_BOLD, pixelHeight,
                                       font)) {
                Log("Diagnostics overlay: DevGUI font %d px (cell %dx%d).", pixelHeight,
                    font.cellWidth, font.cellHeight);
                return &font;
            }
            font = OverlayFont{};
            return nullptr;
        }
    }
    return nullptr;
}

void DrawOverlayFrame(IDXGISwapChain* swapChain);

void DrawOverlay(IDXGISwapChain* swapChain) {
    static thread_local bool inside = false;
    if (inside) {
        return;  // Present1 may forward to Present.
    }
    inside = true;
    DrawOverlayFrame(swapChain);
    inside = false;
}

#define OVERLAY_TRACE(step)                                                            do {                                                                                   if (g_overlayRenderer.frames < 3) {                                                    Log("Diagnostics overlay: frame %llu %s.",                                             static_cast<unsigned long long>(g_overlayRenderer.frames), step);          }                                                                              } while (false)

void DrawOverlayFrame(IDXGISwapChain* swapChain) {
    OverlayRenderer& renderer = g_overlayRenderer;
    if (!g_overlay || renderer.failed) {
        return;
    }
    if (!renderer.ready) {
        if (!InitializeOverlayRenderer(renderer, swapChain)) {
            ReleaseOverlayRenderer(renderer);
            renderer.failed = true;
            return;
        }
    }
    if (swapChain != renderer.swapChain) {
        // Another swap chain: a capture tool, or the game recreated its own. Move
        // to it once the bound one has not presented for two seconds.
        const std::uint64_t now = ReadPerformanceCounter();
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        if (now - renderer.lastBoundPresent < static_cast<std::uint64_t>(frequency.QuadPart) * 2) {
            return;
        }
        ID3D11Device* device = nullptr;
        const bool sameDevice =
            SUCCEEDED(swapChain->GetDevice(__uuidof(ID3D11Device),
                                           reinterpret_cast<void**>(&device))) &&
            device == renderer.device;
        ReleaseOverlayObject(device);
        if (!sameDevice) {
            ReleaseOverlayRenderer(renderer);
            return;  // Re-initialized on the next Present.
        }
        renderer.swapChain = swapChain;
        Log("Diagnostics overlay: moved to a new swap chain on the same device.");
    }
    renderer.lastBoundPresent = ReadPerformanceCounter();
    ID3D11Texture2D* backBuffer = nullptr;
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                    reinterpret_cast<void**>(&backBuffer)))) {
        return;
    }
    D3D11_TEXTURE2D_DESC backDescription{};
    backBuffer->GetDesc(&backDescription);
    ID3D11RenderTargetView* target = nullptr;
    HRESULT targetResult =
        renderer.device->CreateRenderTargetView(backBuffer, nullptr, &target);
    if (FAILED(targetResult)) {
        // Typeless back buffers need an explicit view format.
        D3D11_RENDER_TARGET_VIEW_DESC view{};
        view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        switch (backDescription.Format) {
            case DXGI_FORMAT_R8G8B8A8_TYPELESS: view.Format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
            case DXGI_FORMAT_B8G8R8A8_TYPELESS: view.Format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
            case DXGI_FORMAT_R10G10B10A2_TYPELESS:
                view.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                break;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS:
                view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                break;
            default: break;
        }
        if (view.Format != DXGI_FORMAT_UNKNOWN) {
            targetResult = renderer.device->CreateRenderTargetView(backBuffer, &view, &target);
        }
    }
    backBuffer->Release();
    if (FAILED(targetResult)) {
        if (!renderer.targetFailureLogged) {
            renderer.targetFailureLogged = true;
            Log("Diagnostics overlay: unable to create a render target for back-buffer "
                "format %u; nothing is drawn.", static_cast<unsigned>(backDescription.Format));
        }
        return;
    }

    const float width = static_cast<float>(backDescription.Width);
    const float height = static_cast<float>(backDescription.Height);
    const auto ndcX = [&](float x) { return x / width * 2.0f - 1.0f; };
    const auto ndcY = [&](float y) { return 1.0f - y / height * 2.0f; };

    // Each batch is a vertex range drawn with one font atlas.
    struct Batch {
        const OverlayFont* font;
        UINT first;
        UINT count;
    };
    Batch batches[1 + kDevGuiFontSlots]{};
    std::size_t batchCount = 0;
    OverlayVertex* vertices = nullptr;
    UINT count = 0;
    const auto beginBatch = [&](const OverlayFont* font) {
        if (batchCount != 0 && batches[batchCount - 1].font == font) {
            return;
        }
        if (batchCount < std::size(batches)) {
            batches[batchCount++] = {font, count, 0};
        }
    };
    const auto endBatch = [&]() {
        if (batchCount != 0) {
            batches[batchCount - 1].count = count - batches[batchCount - 1].first;
        }
    };
    const auto cellUv = [](const OverlayFont& font, int index, float& u0, float& v0,
                           float& u1, float& v1) {
        u0 = static_cast<float>(index % kOverlayAtlasColumns) / kOverlayAtlasColumns;
        v0 = static_cast<float>(index / kOverlayAtlasColumns) / kOverlayAtlasRows;
        u1 = u0 + 1.0f / kOverlayAtlasColumns;
        v1 = v0 + 1.0f / kOverlayAtlasRows;
        (void)font;
    };
    const auto appendBox = [&](const OverlayFont& font, float left, float top, float right,
                               float bottom, std::uint32_t color) {
        float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
        cellUv(font, kOverlayCharCount - 1, u0, v0, u1, v1);
        const float su = (u0 + u1) * 0.5f;
        const float sv = (v0 + v1) * 0.5f;
        AppendOverlayQuad(vertices, count, ndcX(left), ndcY(top), ndcX(right), ndcY(bottom),
                          su, sv, su, sv, color);
    };
    const auto appendText = [&](const OverlayFont& font, float x, float y, const char* text,
                                std::uint32_t color) {
        const float cellWidth = static_cast<float>(font.cellWidth);
        const float cellHeight = static_cast<float>(font.cellHeight);
        float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
        for (const char* character = text; *character != '\0'; ++character) {
            const int code = static_cast<unsigned char>(*character);
            if (code > kOverlayFirstChar && code < kOverlayFirstChar + kOverlayCharCount - 1) {
                cellUv(font, code - kOverlayFirstChar, u0, v0, u1, v1);
                AppendOverlayQuad(vertices, count, ndcX(x), ndcY(y), ndcX(x + cellWidth),
                                  ndcY(y + cellHeight), u0, v0, u1, v1, color);
            }
            x += cellWidth;
        }
    };

    std::vector<DevGuiTextEntry> devGui;
    CopyPublishedDevGuiText(devGui);
    if (g_fpsReadout && g_presentMode == 4) {
        // Right-aligned near the top-right corner, in DevGUI's 720p-based units.
        DevGuiTextEntry readout{};
        readout.x = width - 8.0f;
        readout.y = 8.0f;
        readout.scale = 1.0f;
        readout.color = 0xFFFFFFFFu;
        readout.alignment = 1;
        snprintf(readout.text, sizeof(readout.text), "%d FPS rendered / %d shown",
                 g_readoutRenderedFps.load(), g_readoutShownFps.load());
        devGui.push_back(readout);
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    ID3DDeviceContextState* previous = nullptr;
    OVERLAY_TRACE("swapping in the overlay state");
    renderer.context->SwapDeviceContextState(renderer.state, &previous);
    OVERLAY_TRACE("mapping vertices");
    if (SUCCEEDED(renderer.context->Map(renderer.vertexBuffer, 0, D3D11_MAP_WRITE_DISCARD,
                                        0, &mapped))) {
        vertices = static_cast<OverlayVertex*>(mapped.pData);

        // DevGUI lays itself out in screen pixels at a fixed 12 px text size,
        // which is tiny at high resolutions. It is enlarged by an integer factor
        // (DevGuiScale, 0 = height / 720): entries in the left/top half grow
        // from the top-left corner, the rest (the key legend) from the
        // bottom-right corner, so both stay on screen.
        const float devGuiScale = static_cast<float>(
            g_devGuiScale > 0 ? g_devGuiScale
                              : std::max(1, static_cast<int>(height / 720.0f + 0.25f)));
        for (const DevGuiTextEntry& entry : devGui) {
            const OverlayFont* font = AcquireDevGuiFont(renderer, entry.scale * devGuiScale);
            if (font == nullptr) {
                continue;
            }
            beginBatch(font);
            const float textWidth =
                static_cast<float>(strlen(entry.text)) * static_cast<float>(font->cellWidth);
            float x = entry.x < width * 0.5f ? entry.x * devGuiScale
                                             : width - (width - entry.x) * devGuiScale;
            const float y = entry.y < height * 0.5f ? entry.y * devGuiScale
                                                    : height - (height - entry.y) * devGuiScale;
            if (entry.alignment == 1) {
                x -= textWidth;
            } else if (entry.alignment == 2) {
                x -= textWidth * 0.5f;
            }
            if (g_devGuiBacking) {
                appendBox(*font, x - 2.0f, y - 1.0f, x + textWidth + 2.0f,
                          y + static_cast<float>(font->cellHeight) + 1.0f, 0x90000000u);
            }
            appendText(*font, x, y, entry.text, entry.color);
            endBatch();
        }
        renderer.context->Unmap(renderer.vertexBuffer, 0);

        D3D11_VIEWPORT viewport{0.0f, 0.0f, width, height, 0.0f, 1.0f};
        const UINT stride = sizeof(OverlayVertex);
        const UINT offset = 0;
        const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        renderer.context->OMSetRenderTargets(1, &target, nullptr);
        renderer.context->OMSetBlendState(renderer.blend, blendFactor, 0xFFFFFFFFu);
        renderer.context->OMSetDepthStencilState(renderer.depth, 0);
        renderer.context->RSSetState(renderer.rasterizer);
        renderer.context->RSSetViewports(1, &viewport);
        renderer.context->IASetInputLayout(renderer.inputLayout);
        renderer.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        renderer.context->IASetVertexBuffers(0, 1, &renderer.vertexBuffer, &stride, &offset);
        renderer.context->VSSetShader(renderer.vertexShader, nullptr, 0);
        renderer.context->PSSetShader(renderer.pixelShader, nullptr, 0);
        renderer.context->PSSetSamplers(0, 1, &renderer.sampler);
        OVERLAY_TRACE("drawing");
        for (std::size_t batch = 0; batch < batchCount; ++batch) {
            if (batches[batch].count == 0) {
                continue;
            }
            renderer.context->PSSetShaderResources(0, 1, &batches[batch].font->atlas);
            renderer.context->Draw(batches[batch].count, batches[batch].first);
        }
        ID3D11RenderTargetView* none = nullptr;
        renderer.context->OMSetRenderTargets(1, &none, nullptr);
    }
    OVERLAY_TRACE("restoring the game state");
    renderer.context->SwapDeviceContextState(previous, nullptr);
    ReleaseOverlayObject(previous);
    target->Release();
    OVERLAY_TRACE("done");
    if (renderer.frames++ == 0) {
        Log("Diagnostics overlay: first frame drawn with D3D11.");
    }
}

// Logs the swap chain and the game's present arguments the first time each
// swap chain presents, and applies PresentMode. Mailbox needs a windowed
// (composed) swap chain: there sync interval 0 shows the newest finished
// frame at each refresh without tearing. Exclusive fullscreen keeps the
// game's interval, since 0 would tear there. A sync interval forced in the
// GPU driver overrides both.
UINT ApplyPresentMode(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags) {
    if (g_presentMode == 0) {
        return syncInterval;  // Off: leave every present untouched.
    }
    static std::atomic<IDXGISwapChain*> lastLogged{nullptr};
    static std::atomic<IDXGISwapChain*> lastChecked{nullptr};
    static std::atomic<bool> lastWindowed{false};
    static std::atomic<std::uint64_t> lastCheckCounter{0};
    const std::uint64_t now = ReadPerformanceCounter();
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    if (lastChecked.load(std::memory_order_relaxed) != swapChain ||
        now - lastCheckCounter.load(std::memory_order_relaxed) >
            static_cast<std::uint64_t>(frequency.QuadPart)) {
        // GetFullscreenState takes DXGI's fullscreen lock and can deadlock
        // against the window thread during the load-to-menu mode change
        // (seen as startup hangs); the description's Windowed field does not.
        DXGI_SWAP_CHAIN_DESC state{};
        const bool knownWindowed =
            SUCCEEDED(swapChain->GetDesc(&state)) && state.Windowed != FALSE;
        lastWindowed.store(knownWindowed, std::memory_order_relaxed);
        lastChecked.store(swapChain, std::memory_order_relaxed);
        lastCheckCounter.store(now, std::memory_order_relaxed);
    }
    const bool windowed = lastWindowed.load(std::memory_order_relaxed);
    const UINT applied =
        g_presentMode >= 1 && windowed && (flags & DXGI_PRESENT_TEST) == 0 ? 0U
                                                                           : syncInterval;
    if (lastLogged.exchange(swapChain) != swapChain) {
        DXGI_SWAP_CHAIN_DESC description{};
        if (SUCCEEDED(swapChain->GetDesc(&description))) {
            Log("Present: swap chain %p %ux%u, %u buffers, swap effect %u, swap chain "
                "flags 0x%X, %s; game sync interval %u, flags 0x%X; PresentMode=%d "
                "presents with sync interval %u.",
                static_cast<void*>(swapChain), description.BufferDesc.Width,
                description.BufferDesc.Height, description.BufferCount,
                static_cast<unsigned>(description.SwapEffect), description.Flags,
                windowed ? "windowed" : "exclusive fullscreen", syncInterval, flags,
                g_presentMode, applied);
        }
    }
    return applied;
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* swapChain, UINT syncInterval,
                                      UINT flags) {
    if ((flags & DXGI_PRESENT_TEST) == 0) {
        DrawOverlay(swapChain);
    }
    HRESULT mailboxResult = S_OK;
    if (g_presentMode == 3 && MailboxGamePresent(swapChain, flags, &mailboxResult)) {
        return mailboxResult;
    }
    if (g_presentMode == 4 && (flags & DXGI_PRESENT_TEST) == 0) {
        if (PacedPresentSkip(swapChain, flags)) {
            if (g_skippedTestPresent) {
                // Shows nothing, but overlays that hook the real Present (Steam's
                // FPS counter) see one call per rendered frame.
                g_originalPresent(swapChain, 0, DXGI_PRESENT_TEST);
            }
            return S_OK;
        }
        ApplyPresentMode(swapChain, syncInterval, flags);  // logs the "Present:" line once
        return PacedPresentForward(swapChain, flags, false, nullptr);
    }
    syncInterval = ApplyPresentMode(swapChain, syncInterval, flags);
    const HRESULT result = g_originalPresent(swapChain, syncInterval, flags);
    static std::atomic<int> failures{0};
    if (FAILED(result) && failures.fetch_add(1) < 4) {
        Log("Diagnostics overlay: Present returned 0x%08lX.", static_cast<unsigned long>(result));
    }
    return result;
}

HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* swapChain, UINT syncInterval,
                                       UINT flags,
                                       const DXGI_PRESENT_PARAMETERS* parameters) {
    if ((flags & DXGI_PRESENT_TEST) == 0) {
        DrawOverlay(swapChain);
    }
    HRESULT mailboxResult = S_OK;
    if (g_presentMode == 3 && MailboxGamePresent(swapChain, flags, &mailboxResult)) {
        return mailboxResult;
    }
    if (g_presentMode == 4 && (flags & DXGI_PRESENT_TEST) == 0) {
        if (PacedPresentSkip(swapChain, flags)) {
            return S_OK;
        }
        ApplyPresentMode(swapChain, syncInterval, flags);
        return PacedPresentForward(swapChain, flags, true, parameters);
    }
    syncInterval = ApplyPresentMode(swapChain, syncInterval, flags);
    return g_originalPresent1(swapChain, syncInterval, flags, parameters);
}

bool ReplaceSwapChainSlot(void** vtable, std::size_t slot, const void* replacement,
                          void** original) {
    DWORD oldProtection = 0;
    if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &oldProtection)) {
        return false;
    }
    *original = InterlockedExchangePointer(&vtable[slot], const_cast<void*>(replacement));
    DWORD ignored = 0;
    VirtualProtect(&vtable[slot], sizeof(void*), oldProtection, &ignored);
    return true;
}

// Startup recreates the device, so the Present hook (and its probe device) is
// installed only once the game has presented rendered views for a while; it
// runs on its own thread so the frame that triggers it is not delayed.
DWORD WINAPI OverlayPresentHookThread(void*);

void TryInstallOverlayPresentHook() {
    static bool started = false;
    if (!(g_overlay || g_presentMode != 0) || started ||
        g_presentationSerial.load(std::memory_order_acquire) < 240) {
        return;
    }
    started = true;
    HANDLE thread = CreateThread(nullptr, 0, OverlayPresentHookThread, nullptr, 0, nullptr);
    if (thread != nullptr) {
        CloseHandle(thread);
    }
}

// Creates a throwaway device and swap chain to find the DXGI swap-chain vtable,
// which every swap chain in the process shares, and replaces Present/Present1.
bool InstallOverlayPresentHook() {
    if (g_originalPresent != nullptr) {
        // PresentMode=3 hooked Present when the game created its swap chain.
        Log("Diagnostics overlay: Present was already hooked at swap-chain creation.");
        return true;
    }
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    const auto create = d3d11 != nullptr
        ? reinterpret_cast<D3D11CreateDeviceAndSwapChainFn>(
              GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"))
        : nullptr;
    if (create == nullptr) {
        Log("Diagnostics overlay: d3d11.dll is unavailable; the overlay was not installed.");
        return false;
    }
    HWND window = CreateWindowExW(0, L"STATIC", L"d2-high-fps-fix overlay probe",
                                  WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, nullptr,
                                  nullptr);
    if (window == nullptr) {
        Log("Diagnostics overlay: unable to create the probe window; the overlay was not "
            "installed.");
        return false;
    }
    DXGI_SWAP_CHAIN_DESC description{};
    description.BufferDesc.Width = 64;
    description.BufferDesc.Height = 64;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = 1;
    description.OutputWindow = window;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain* swapChain = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    g_creatingProbeSwapChain.store(true, std::memory_order_release);
    const HRESULT result = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                  D3D11_SDK_VERSION, &description, &swapChain, &device,
                                  nullptr, &context);
    g_creatingProbeSwapChain.store(false, std::memory_order_release);
    bool installed = false;
    if (SUCCEEDED(result) && swapChain != nullptr) {
        void** vtable = *reinterpret_cast<void***>(swapChain);
        void* original = nullptr;
        installed = ReplaceSwapChainSlot(vtable, kSwapChainPresentSlot,
                                         reinterpret_cast<const void*>(&HookPresent),
                                         &original);
        if (installed) {
            g_originalPresent = reinterpret_cast<PresentFn>(original);
            IDXGISwapChain1* swapChain1 = nullptr;
            if (SUCCEEDED(swapChain->QueryInterface(__uuidof(IDXGISwapChain1),
                                                    reinterpret_cast<void**>(&swapChain1)))) {
                void** vtable1 = *reinterpret_cast<void***>(swapChain1);
                void* original1 = nullptr;
                if (ReplaceSwapChainSlot(vtable1, kSwapChainPresent1Slot,
                                         reinterpret_cast<const void*>(&HookPresent1),
                                         &original1)) {
                    g_originalPresent1 = reinterpret_cast<Present1Fn>(original1);
                }
                swapChain1->Release();
            }
        }
    }
    ReleaseOverlayObject(context);
    ReleaseOverlayObject(device);
    ReleaseOverlayObject(swapChain);
    DestroyWindow(window);
    if (!installed) {
        Log("Diagnostics overlay: unable to hook IDXGISwapChain::Present (0x%08lX); the "
            "overlay was not installed.", static_cast<unsigned long>(result));
        return false;
    }
    Log("Diagnostics overlay: hooked IDXGISwapChain::Present%s; DevGUI is drawn "
        "through it.", g_originalPresent1 != nullptr ? " and Present1" : "");
    return true;
}

DWORD WINAPI OverlayPresentHookThread(void*) {
    InstallOverlayPresentHook();
    return 0;
}

// ---------------------------------------------------------------------------
// PresentMode=2: flip-discard swap chain.
//
// The game creates a blt-model (DXGI_SWAP_EFFECT_DISCARD) swap chain with two
// buffers. Windows 11 "Optimizations for windowed games" upgrades it to a
// two-buffer flip chain without the tearing flag, and that chain blocks at the
// refresh rate. Here the system DXGI factory's CreateSwapChain and
// CreateSwapChainForHwnd are hooked (below ReShade/Luma, which call the real
// factory) and a windowed blt request becomes FLIP_DISCARD with 3 buffers,
// still without the tearing flag. With sync interval 0 the compositor then
// replaces a queued frame with the newer one instead of blocking, if Windows
// honours that for a composed flip chain; this is the experiment.
//
// Flip chains cannot use an _SRGB buffer format, so an sRGB request is
// created as the matching UNORM format and the render-target views the game
// creates on the back buffer are given the sRGB format back (D3D11 allows an
// sRGB view of a flip chain's UNORM buffer), which keeps the gamma unchanged.
// ---------------------------------------------------------------------------

constexpr std::size_t kFactoryCreateSwapChainSlot = 10;
constexpr std::size_t kFactory2CreateSwapChainForHwndSlot = 15;
constexpr std::size_t kSwapChainResizeBuffersSlot = 13;
constexpr std::size_t kDeviceCreateRenderTargetViewSlot = 9;
constexpr UINT kFlipBufferCount = 3;

using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*,
                                                      DXGI_SWAP_CHAIN_DESC*,
                                                      IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT,
                                                    DXGI_FORMAT, UINT);
using CreateRenderTargetViewFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*,
    ID3D11RenderTargetView**);
using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);

CreateSwapChainFn g_originalCreateSwapChain = nullptr;
CreateSwapChainForHwndFn g_originalCreateSwapChainForHwnd = nullptr;
ResizeBuffersFn g_originalResizeBuffers = nullptr;
CreateRenderTargetViewFn g_originalCreateRenderTargetView = nullptr;
std::atomic<IDXGISwapChain*> g_flipSwapChain{nullptr};
std::atomic<ID3D11Resource*> g_flipBackBuffer{nullptr};
std::atomic<DXGI_FORMAT> g_flipViewFormat{DXGI_FORMAT_UNKNOWN};
std::atomic<int> g_flipViewRemaps{0};

// Returns the flip-compatible buffer format for a requested format, or
// DXGI_FORMAT_UNKNOWN when the request cannot be a flip chain. viewFormat
// receives the sRGB format the game expects its views to have, if any.
DXGI_FORMAT FlipBufferFormat(DXGI_FORMAT requested, DXGI_FORMAT* viewFormat) {
    *viewFormat = DXGI_FORMAT_UNKNOWN;
    switch (requested) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            *viewFormat = requested;
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            *viewFormat = requested;
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return requested;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

bool IsBltSwapEffect(DXGI_SWAP_EFFECT effect) {
    return effect == DXGI_SWAP_EFFECT_DISCARD || effect == DXGI_SWAP_EFFECT_SEQUENTIAL;
}

HRESULT STDMETHODCALLTYPE HookCreateRenderTargetView(
    ID3D11Device* device, ID3D11Resource* resource,
    const D3D11_RENDER_TARGET_VIEW_DESC* description, ID3D11RenderTargetView** view) {
    const DXGI_FORMAT viewFormat = g_flipViewFormat.load(std::memory_order_acquire);
    if (resource != nullptr && viewFormat != DXGI_FORMAT_UNKNOWN &&
        resource == g_flipBackBuffer.load(std::memory_order_acquire)) {
        D3D11_RENDER_TARGET_VIEW_DESC remapped{};
        if (description == nullptr) {
            remapped.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            remapped.Texture2D.MipSlice = 0;
        } else {
            remapped = *description;
        }
        DXGI_FORMAT unused = DXGI_FORMAT_UNKNOWN;
        if (remapped.Format == DXGI_FORMAT_UNKNOWN ||
            remapped.Format == FlipBufferFormat(viewFormat, &unused)) {
            remapped.Format = viewFormat;
            if (g_flipViewRemaps.fetch_add(1) < 4) {
                Log("PresentMode=2: back-buffer render-target view created as format %u "
                    "(sRGB, as the game's swap chain format).",
                    static_cast<unsigned>(viewFormat));
            }
            return g_originalCreateRenderTargetView(device, resource, &remapped, view);
        }
    }
    return g_originalCreateRenderTargetView(device, resource, description, view);
}

void HookDeviceRenderTargetViews(IUnknown* deviceUnknown) {
    if (g_originalCreateRenderTargetView != nullptr || deviceUnknown == nullptr) {
        return;
    }
    ID3D11Device* device = nullptr;
    if (FAILED(deviceUnknown->QueryInterface(__uuidof(ID3D11Device),
                                             reinterpret_cast<void**>(&device)))) {
        Log("PresentMode=2: the swap chain's device is not a D3D11 device; sRGB views "
            "are not remapped.");
        return;
    }
    void** vtable = *reinterpret_cast<void***>(device);
    void* original = nullptr;
    if (ReplaceSwapChainSlot(vtable, kDeviceCreateRenderTargetViewSlot,
                             reinterpret_cast<const void*>(&HookCreateRenderTargetView),
                             &original)) {
        g_originalCreateRenderTargetView = reinterpret_cast<CreateRenderTargetViewFn>(original);
    }
    device->Release();
}

void RememberFlipBackBuffer(IDXGISwapChain* swapChain) {
    ID3D11Texture2D* buffer = nullptr;
    if (SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                       reinterpret_cast<void**>(&buffer)))) {
        // Only the identity is kept; the swap chain owns the buffer.
        g_flipBackBuffer.store(buffer, std::memory_order_release);
        buffer->Release();
    }
}

bool MailboxOwnsSwapChain(IDXGISwapChain* swapChain);
HRESULT MailboxResizeBuffers(IDXGISwapChain* swapChain, UINT bufferCount, UINT width,
                             UINT height, DXGI_FORMAT format, UINT flags);
HRESULT MailboxCreateSwapChain(IDXGIFactory* factory, IUnknown* device,
                               DXGI_SWAP_CHAIN_DESC* description, IDXGISwapChain** swapChain);
HRESULT MailboxCreateSwapChainForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND window,
                                      const DXGI_SWAP_CHAIN_DESC1* description,
                                      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
                                      IDXGIOutput* output, IDXGISwapChain1** swapChain);

HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* swapChain, UINT bufferCount,
                                            UINT width, UINT height, DXGI_FORMAT format,
                                            UINT flags) {
    if (g_presentMode == 3 && MailboxOwnsSwapChain(swapChain)) {
        return MailboxResizeBuffers(swapChain, bufferCount, width, height, format, flags);
    }
    if (swapChain != g_flipSwapChain.load(std::memory_order_acquire)) {
        return g_originalResizeBuffers(swapChain, bufferCount, width, height, format, flags);
    }
    g_flipBackBuffer.store(nullptr, std::memory_order_release);
    if (bufferCount != 0) {
        bufferCount = std::max(bufferCount, kFlipBufferCount);
    }
    if (format != DXGI_FORMAT_UNKNOWN) {
        DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
        const DXGI_FORMAT flipFormat = FlipBufferFormat(format, &viewFormat);
        if (flipFormat != DXGI_FORMAT_UNKNOWN) {
            format = flipFormat;
            g_flipViewFormat.store(viewFormat, std::memory_order_release);
        }
    }
    const HRESULT result =
        g_originalResizeBuffers(swapChain, bufferCount, width, height, format, flags);
    if (SUCCEEDED(result)) {
        RememberFlipBackBuffer(swapChain);
    } else {
        Log("PresentMode=2: ResizeBuffers(%u, %ux%u, format %u) failed with 0x%08lX.",
            bufferCount, width, height, static_cast<unsigned>(format),
            static_cast<unsigned long>(result));
    }
    return result;
}

void AdoptFlipSwapChain(IDXGISwapChain* swapChain, IUnknown* device,
                        DXGI_FORMAT viewFormat) {
    g_flipViewFormat.store(viewFormat, std::memory_order_release);
    g_flipSwapChain.store(swapChain, std::memory_order_release);
    RememberFlipBackBuffer(swapChain);
    if (viewFormat != DXGI_FORMAT_UNKNOWN) {
        HookDeviceRenderTargetViews(device);
    }
    if (g_originalResizeBuffers == nullptr) {
        void** vtable = *reinterpret_cast<void***>(swapChain);
        void* original = nullptr;
        if (ReplaceSwapChainSlot(vtable, kSwapChainResizeBuffersSlot,
                                 reinterpret_cast<const void*>(&HookResizeBuffers),
                                 &original)) {
            g_originalResizeBuffers = reinterpret_cast<ResizeBuffersFn>(original);
        }
    }
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* factory, IUnknown* device,
                                              DXGI_SWAP_CHAIN_DESC* description,
                                              IDXGISwapChain** swapChain) {
    if (g_creatingProbeSwapChain.load(std::memory_order_acquire)) {
        return g_originalCreateSwapChain(factory, device, description, swapChain);
    }
    if (g_presentMode == 3) {
        return MailboxCreateSwapChain(factory, device, description, swapChain);
    }
    if (description == nullptr || !description->Windowed ||
        !IsBltSwapEffect(description->SwapEffect) || description->SampleDesc.Count != 1) {
        if (description != nullptr) {
            Log("PresentMode=2: swap chain left as requested (swap effect %u, %s, %u "
                "samples).", static_cast<unsigned>(description->SwapEffect),
                description->Windowed ? "windowed" : "exclusive fullscreen",
                description->SampleDesc.Count);
        }
        return g_originalCreateSwapChain(factory, device, description, swapChain);
    }
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    const DXGI_FORMAT flipFormat = FlipBufferFormat(description->BufferDesc.Format, &viewFormat);
    if (flipFormat == DXGI_FORMAT_UNKNOWN) {
        Log("PresentMode=2: buffer format %u has no flip-model equivalent; swap chain left "
            "as requested.", static_cast<unsigned>(description->BufferDesc.Format));
        return g_originalCreateSwapChain(factory, device, description, swapChain);
    }
    DXGI_SWAP_CHAIN_DESC flip = *description;
    flip.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    flip.BufferCount = std::max(description->BufferCount, kFlipBufferCount);
    flip.BufferDesc.Format = flipFormat;
    const HRESULT result = g_originalCreateSwapChain(factory, device, &flip, swapChain);
    if (SUCCEEDED(result) && swapChain != nullptr && *swapChain != nullptr) {
        AdoptFlipSwapChain(*swapChain, device, viewFormat);
        Log("PresentMode=2: created %ux%u swap chain as flip-discard with %u buffers "
            "(requested swap effect %u, %u buffers, format %u; buffer format %u; flags "
            "0x%X).", flip.BufferDesc.Width, flip.BufferDesc.Height, flip.BufferCount,
            static_cast<unsigned>(description->SwapEffect), description->BufferCount,
            static_cast<unsigned>(description->BufferDesc.Format),
            static_cast<unsigned>(flipFormat), flip.Flags);
        return result;
    }
    Log("PresentMode=2: flip-discard creation failed with 0x%08lX; creating the swap chain "
        "as requested.", static_cast<unsigned long>(result));
    return g_originalCreateSwapChain(factory, device, description, swapChain);
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(
    IDXGIFactory2* factory, IUnknown* device, HWND window,
    const DXGI_SWAP_CHAIN_DESC1* description,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output,
    IDXGISwapChain1** swapChain) {
    const bool windowed = fullscreen == nullptr || fullscreen->Windowed;
    if (g_presentMode == 3 && !g_creatingProbeSwapChain.load(std::memory_order_acquire)) {
        return MailboxCreateSwapChainForHwnd(factory, device, window, description, fullscreen,
                                             output, swapChain);
    }
    if (g_creatingProbeSwapChain.load(std::memory_order_acquire) || description == nullptr ||
        !windowed || !IsBltSwapEffect(description->SwapEffect) ||
        description->SampleDesc.Count != 1) {
        return g_originalCreateSwapChainForHwnd(factory, device, window, description,
                                                fullscreen, output, swapChain);
    }
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    const DXGI_FORMAT flipFormat = FlipBufferFormat(description->Format, &viewFormat);
    if (flipFormat == DXGI_FORMAT_UNKNOWN) {
        return g_originalCreateSwapChainForHwnd(factory, device, window, description,
                                                fullscreen, output, swapChain);
    }
    DXGI_SWAP_CHAIN_DESC1 flip = *description;
    flip.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    flip.BufferCount = std::max(description->BufferCount, kFlipBufferCount);
    flip.Format = flipFormat;
    flip.Scaling = DXGI_SCALING_STRETCH;
    const HRESULT result = g_originalCreateSwapChainForHwnd(factory, device, window, &flip,
                                                            fullscreen, output, swapChain);
    if (SUCCEEDED(result) && swapChain != nullptr && *swapChain != nullptr) {
        AdoptFlipSwapChain(*swapChain, device, viewFormat);
        Log("PresentMode=2: created %ux%u swap chain (ForHwnd) as flip-discard with %u "
            "buffers (requested swap effect %u, format %u).", flip.Width, flip.Height,
            flip.BufferCount, static_cast<unsigned>(description->SwapEffect),
            static_cast<unsigned>(description->Format));
        return result;
    }
    Log("PresentMode=2: flip-discard creation (ForHwnd) failed with 0x%08lX; creating the "
        "swap chain as requested.", static_cast<unsigned long>(result));
    return g_originalCreateSwapChainForHwnd(factory, device, window, description, fullscreen,
                                            output, swapChain);
}

// Hooks the system DXGI factory vtable (shared by every factory in the
// process). dxgi.dll is loaded from System32 explicitly, because the one in
// the game folder is ReShade's proxy.
bool InstallFlipSwapChainHooks() {
    wchar_t path[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (length == 0 || length + 10 >= MAX_PATH) {
        return false;
    }
    wcscat_s(path, L"\\dxgi.dll");
    HMODULE dxgi = LoadLibraryW(path);
    const auto create = dxgi != nullptr
        ? reinterpret_cast<CreateDXGIFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1"))
        : nullptr;
    IDXGIFactory2* factory = nullptr;
    if (create == nullptr ||
        FAILED(create(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory)))) {
        Log("PresentMode=2: unable to create a system DXGI factory; the swap chain is left "
            "to the game.");
        return false;
    }
    void** vtable = *reinterpret_cast<void***>(factory);
    void* original = nullptr;
    bool installed = false;
    if (ReplaceSwapChainSlot(vtable, kFactoryCreateSwapChainSlot,
                             reinterpret_cast<const void*>(&HookCreateSwapChain), &original)) {
        g_originalCreateSwapChain = reinterpret_cast<CreateSwapChainFn>(original);
        installed = true;
    }
    if (ReplaceSwapChainSlot(vtable, kFactory2CreateSwapChainForHwndSlot,
                             reinterpret_cast<const void*>(&HookCreateSwapChainForHwnd),
                             &original)) {
        g_originalCreateSwapChainForHwnd = reinterpret_cast<CreateSwapChainForHwndFn>(original);
    }
    factory->Release();
    if (g_presentMode == 3) {
        Log(installed ? "PresentMode=3: hooked the system DXGI factory; the game's swap chain "
                        "gets a proxy back buffer and a plugin present thread."
                      : "PresentMode=3: unable to hook the DXGI factory.");
    } else {
        Log(installed ? "PresentMode=2: hooked the system DXGI factory; a windowed blt swap "
                        "chain will be created as flip-discard with 3 buffers (no tearing "
                        "flag)."
                      : "PresentMode=2: unable to hook the DXGI factory.");
    }
    return installed;
}

// ---------------------------------------------------------------------------
// PresentMode=3: plugin-owned mailbox presentation.
//
// The game's blt swap chain only exposes buffer 0, which is both the buffer
// the game draws into and the one Present shows, so presenting it from another
// thread would show half-drawn frames. Instead:
//
//  - When the game creates its swap chain (system DXGI factory hook, below
//    ReShade and Luma, which call the real factory), GetBuffer is hooked so
//    every caller - the game, ReShade, Luma, this plugin's overlay - gets a
//    proxy texture with the real back buffer's size, format and bind flags.
//    Only the present thread touches the real back buffer.
//  - The game's Present (after ReShade/Luma and the overlay have drawn into
//    the proxy) copies the proxy into the oldest of 3 ring textures, stamps it
//    with the QPC time and returns S_OK without presenting. An event query per
//    frame keeps at most 2 frames in flight, the job Present's own blocking
//    normally does.
//  - The present thread presents at most once per DWM refresh period. Below
//    the refresh rate each new frame is presented as soon as it arrives, so
//    G-Sync/VRR keeps working. Above it, the frame whose timestamp is closest
//    to one refresh period after the last shown frame is chosen, which keeps
//    the shown frames evenly spaced in game time instead of dropping frames at
//    random (what plain mailbox does).
//  - The immediate context is shared by the two threads, so the device is put
//    in multithread-protected mode (ID3D11Multithread).
//
// Exclusive fullscreen, a failed Present (device removed) or a failed resource
// creation fall back to presenting synchronously on the game thread (proxy
// copied into the real buffer, then the real Present). PresentMode=3 refuses
// to engage when Luma frame generation is enabled (ReShade.ini [Luma]
// FrameGen=1), since that owns presentation through its own swap-chain proxy.
//
// Not yet done (phase 2): telling the interpolation the predicted display time
// of a frame. The frame choice above evens out the spacing, but each frame is
// still interpolated for the time it was rendered, not the time it is shown.
// ---------------------------------------------------------------------------

constexpr std::size_t kSwapChainGetBufferSlot = 9;
constexpr std::size_t kMailboxSlotCount = 3;
constexpr std::size_t kMailboxQueryCount = 3;  // frames in flight + 1
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

using GetBufferFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
using DwmGetCompositionTimingInfoFn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);

GetBufferFn g_originalGetBuffer = nullptr;

struct MailboxSlot {
    ID3D11Texture2D* texture = nullptr;
    std::uint64_t qpc = 0;
    std::uint64_t sequence = 0;
};

struct MailboxState {
    IDXGISwapChain* swapChain = nullptr;  // referenced
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    ID3D11Multithread* multithread = nullptr;
    ID3D11Texture2D* realBuffer = nullptr;
    ID3D11Texture2D* proxy = nullptr;
    std::array<MailboxSlot, kMailboxSlotCount> slots{};
    std::array<ID3D11Query*, kMailboxQueryCount> queries{};
    std::uint64_t sequence = 0;
    std::uint64_t frameIndex = 0;
    bool windowed = true;
    bool asynchronous = false;  // present thread presents; else the game thread does
};

MailboxState g_mailbox;
std::atomic<ID3D11Resource*> g_mailboxProxyResource{nullptr};
std::atomic<DXGI_FORMAT> g_mailboxProxyFormat{DXGI_FORMAT_UNKNOWN};
// g_mailboxPresentLock: held by the present thread across copy+Present and by
// ResizeBuffers/adoption while resources change. g_mailboxLock: the ring and
// the copies into and out of it. Order: present lock, then ring lock.
SRWLOCK g_mailboxPresentLock = SRWLOCK_INIT;
SRWLOCK g_mailboxLock = SRWLOCK_INIT;
std::atomic<IDXGISwapChain*> g_mailboxSwapChain{nullptr};
HANDLE g_mailboxEvent = nullptr;
std::atomic<bool> g_mailboxThreadStarted{false};

// Statistics, reset by the present thread every 5 seconds.
std::atomic<std::uint64_t> g_mailboxGameFrames{0};
std::atomic<std::uint64_t> g_mailboxGameTicks{0};      // QPC in the game-thread path
std::atomic<std::uint64_t> g_mailboxThrottleTicks{0};  // QPC waiting on frames in flight

bool MailboxOwnsSwapChain(IDXGISwapChain* swapChain) {
    return swapChain != nullptr && !g_mailboxShuttingDown.load(std::memory_order_acquire) &&
           swapChain == g_mailboxSwapChain.load(std::memory_order_acquire);
}

bool LumaFrameGenerationEnabled() {
    wchar_t path[MAX_PATH]{};
    BuildSiblingPath(path, MAX_PATH, L"ReShade.ini");
    return GetPrivateProfileIntW(L"Luma", L"FrameGen", 0, path) != 0;
}

std::uint64_t QpcFrequency() {
    static const std::uint64_t frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return static_cast<std::uint64_t>(value.QuadPart);
    }();
    return frequency;
}

// Releases every resource except the swap chain reference. Caller holds both locks.
void ReleaseMailboxResources() {
    g_mailboxProxyResource.store(nullptr, std::memory_order_release);
    ReleaseOverlayObject(g_mailbox.proxy);
    ReleaseOverlayObject(g_mailbox.realBuffer);
    for (MailboxSlot& slot : g_mailbox.slots) {
        ReleaseOverlayObject(slot.texture);
        slot.qpc = 0;
        slot.sequence = 0;
    }
    for (ID3D11Query*& query : g_mailbox.queries) {
        ReleaseOverlayObject(query);
    }
    g_mailbox.asynchronous = false;
}

// Creates the proxy, ring and queries for the swap chain's current buffers.
// Caller holds both locks. On failure the proxy is left null, so GetBuffer
// hands out the real buffer and the game presents normally.
bool CreateMailboxResources() {
    if (FAILED(g_originalGetBuffer(g_mailbox.swapChain, 0, __uuidof(ID3D11Texture2D),
                                   reinterpret_cast<void**>(&g_mailbox.realBuffer)))) {
        Log("PresentMode=3: unable to get the real back buffer; presenting normally.");
        return false;
    }
    D3D11_TEXTURE2D_DESC description{};
    g_mailbox.realBuffer->GetDesc(&description);
    D3D11_TEXTURE2D_DESC proxyDescription = description;
    proxyDescription.BindFlags |= D3D11_BIND_RENDER_TARGET;
    proxyDescription.MiscFlags = 0;
    proxyDescription.Usage = D3D11_USAGE_DEFAULT;
    proxyDescription.CPUAccessFlags = 0;
    HRESULT result = g_mailbox.device->CreateTexture2D(&proxyDescription, nullptr,
                                                       &g_mailbox.proxy);
    for (MailboxSlot& slot : g_mailbox.slots) {
        if (SUCCEEDED(result)) {
            result = g_mailbox.device->CreateTexture2D(&proxyDescription, nullptr,
                                                       &slot.texture);
        }
    }
    D3D11_QUERY_DESC queryDescription{D3D11_QUERY_EVENT, 0};
    for (ID3D11Query*& query : g_mailbox.queries) {
        if (SUCCEEDED(result)) {
            result = g_mailbox.device->CreateQuery(&queryDescription, &query);
        }
    }
    if (FAILED(result)) {
        Log("PresentMode=3: unable to create the proxy back buffer (0x%08lX); presenting "
            "normally.", static_cast<unsigned long>(result));
        ReleaseMailboxResources();
        return false;
    }
    g_mailboxProxyFormat.store(description.Format, std::memory_order_release);
    g_mailboxProxyResource.store(g_mailbox.proxy, std::memory_order_release);
    DXGI_SWAP_CHAIN_DESC chain{};
    g_mailbox.windowed = SUCCEEDED(g_mailbox.swapChain->GetDesc(&chain)) && chain.Windowed;
    g_mailbox.asynchronous = g_mailbox.windowed && g_mailboxPresentThread;
    // The sequence stays monotonic across resizes: the present thread compares
    // it against the last frame it showed. Slots restart empty (sequence 0).
    g_mailbox.frameIndex = 0;
    Log("PresentMode=3: proxy back buffer %ux%u format %u bind 0x%X ready; %s.",
        description.Width, description.Height, static_cast<unsigned>(description.Format),
        description.BindFlags,
        g_mailbox.asynchronous ? "the plugin present thread presents"
        : !g_mailbox.windowed  ? "exclusive fullscreen, the game thread presents"
                               : "PresentThread=0, the game thread presents");
    return true;
}

// Luma upgrades the real back buffer (e.g. to R16G16B16A16_FLOAT) and rewrites
// the game's view formats for the buffers it recognizes; the proxy copies the
// upgraded format, so a view the game asks for in its original format (sRGB
// R8G8B8A8) would fail and leave the game with a null view. Views on the
// proxy therefore take the proxy's format, and any failed view creation is
// logged.
using CreateShaderResourceViewFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11Device*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*,
    ID3D11ShaderResourceView**);
CreateRenderTargetViewFn g_mailboxOriginalCreateRtv = nullptr;
CreateShaderResourceViewFn g_mailboxOriginalCreateSrv = nullptr;

void DescribeResourceForLog(ID3D11Resource* resource, char* out, std::size_t size) {
    ID3D11Texture2D* texture = nullptr;
    if (resource != nullptr &&
        SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
                                           reinterpret_cast<void**>(&texture)))) {
        D3D11_TEXTURE2D_DESC d{};
        texture->GetDesc(&d);
        texture->Release();
        snprintf(out, size, "texture %ux%u format %u bind 0x%X", d.Width, d.Height,
                 static_cast<unsigned>(d.Format), d.BindFlags);
    } else {
        snprintf(out, size, "resource %p", static_cast<void*>(resource));
    }
}

HRESULT STDMETHODCALLTYPE HookMailboxCreateRtv(ID3D11Device* device, ID3D11Resource* resource,
                                               const D3D11_RENDER_TARGET_VIEW_DESC* description,
                                               ID3D11RenderTargetView** view) {
    const DXGI_FORMAT proxyFormat = g_mailboxProxyFormat.load(std::memory_order_acquire);
    if (resource != nullptr && resource == g_mailboxProxyResource.load(std::memory_order_acquire) &&
        description != nullptr && description->Format != proxyFormat &&
        description->Format != DXGI_FORMAT_UNKNOWN) {
        D3D11_RENDER_TARGET_VIEW_DESC remapped = *description;
        remapped.Format = proxyFormat;
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 6) {
            Log("PresentMode=3: back-buffer render-target view format %u remapped to the "
                "proxy's format %u.", static_cast<unsigned>(description->Format),
                static_cast<unsigned>(proxyFormat));
        }
        return g_mailboxOriginalCreateRtv(device, resource, &remapped, view);
    }
    const HRESULT result = g_mailboxOriginalCreateRtv(device, resource, description, view);
    static std::atomic<int> failures{0};
    if (FAILED(result) && failures.fetch_add(1) < 8) {
        char text[128]{};
        DescribeResourceForLog(resource, text, sizeof(text));
        Log("PresentMode=3: CreateRenderTargetView failed 0x%08lX on %s%s (view format %u).",
            static_cast<unsigned long>(result), text,
            resource == g_mailboxProxyResource.load() ? " [proxy]" : "",
            description != nullptr ? static_cast<unsigned>(description->Format) : 0u);
    }
    return result;
}

HRESULT STDMETHODCALLTYPE HookMailboxCreateSrv(ID3D11Device* device, ID3D11Resource* resource,
                                               const D3D11_SHADER_RESOURCE_VIEW_DESC* description,
                                               ID3D11ShaderResourceView** view) {
    const DXGI_FORMAT proxyFormat = g_mailboxProxyFormat.load(std::memory_order_acquire);
    if (resource != nullptr && resource == g_mailboxProxyResource.load(std::memory_order_acquire) &&
        description != nullptr && description->Format != proxyFormat &&
        description->Format != DXGI_FORMAT_UNKNOWN) {
        D3D11_SHADER_RESOURCE_VIEW_DESC remapped = *description;
        remapped.Format = proxyFormat;
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 6) {
            Log("PresentMode=3: back-buffer shader-resource view format %u remapped to the "
                "proxy's format %u.", static_cast<unsigned>(description->Format),
                static_cast<unsigned>(proxyFormat));
        }
        return g_mailboxOriginalCreateSrv(device, resource, &remapped, view);
    }
    const HRESULT result = g_mailboxOriginalCreateSrv(device, resource, description, view);
    static std::atomic<int> failures{0};
    if (FAILED(result) && failures.fetch_add(1) < 8) {
        char text[128]{};
        DescribeResourceForLog(resource, text, sizeof(text));
        Log("PresentMode=3: CreateShaderResourceView failed 0x%08lX on %s%s (view format %u).",
            static_cast<unsigned long>(result), text,
            resource == g_mailboxProxyResource.load() ? " [proxy]" : "",
            description != nullptr ? static_cast<unsigned>(description->Format) : 0u);
    }
    return result;
}

void HookMailboxDeviceViews(ID3D11Device* device) {
    if (g_mailboxOriginalCreateRtv != nullptr) {
        return;
    }
    void** vtable = *reinterpret_cast<void***>(device);
    void* original = nullptr;
    if (ReplaceSwapChainSlot(vtable, kDeviceCreateRenderTargetViewSlot,
                             reinterpret_cast<const void*>(&HookMailboxCreateRtv), &original)) {
        g_mailboxOriginalCreateRtv = reinterpret_cast<CreateRenderTargetViewFn>(original);
    }
    if (ReplaceSwapChainSlot(vtable, 7, reinterpret_cast<const void*>(&HookMailboxCreateSrv),
                             &original)) {
        g_mailboxOriginalCreateSrv = reinterpret_cast<CreateShaderResourceViewFn>(original);
    }
}

HRESULT STDMETHODCALLTYPE HookGetBuffer(IDXGISwapChain* swapChain, UINT buffer, REFIID riid,
                                        void** surface) {
    if (buffer == 0 && surface != nullptr && MailboxOwnsSwapChain(swapChain)) {
        AcquireSRWLockShared(&g_mailboxLock);
        ID3D11Texture2D* proxy = g_mailbox.proxy;
        const HRESULT result = proxy != nullptr ? proxy->QueryInterface(riid, surface) : E_FAIL;
        ReleaseSRWLockShared(&g_mailboxLock);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 12) {
            Log("PresentMode=3: GetBuffer(0, riid %08lX) from %p -> %s (0x%08lX).",
                riid.Data1, _ReturnAddress(), proxy != nullptr ? "proxy" : "real buffer",
                static_cast<unsigned long>(result));
        }
        if (proxy != nullptr) {
            return result;
        }
    }
    return g_originalGetBuffer(swapChain, buffer, riid, surface);
}

// Copies the proxy into the real buffer and presents on the calling thread.
// Caller holds both locks.
HRESULT PresentMailboxSynchronously(UINT flags) {
    g_mailbox.context->CopyResource(g_mailbox.realBuffer, g_mailbox.proxy);
    return g_originalPresent(g_mailbox.swapChain, 0, flags);
}

bool MailboxGamePresent(IDXGISwapChain* swapChain, UINT flags, HRESULT* result) {
    if (!MailboxOwnsSwapChain(swapChain)) {
        return false;
    }
    if ((flags & DXGI_PRESENT_TEST) != 0) {
        return false;  // Occlusion test: let the real Present answer it.
    }
    const std::uint64_t start = ReadPerformanceCounter();
    AcquireSRWLockExclusive(&g_mailboxLock);
    if (g_mailbox.proxy == nullptr) {
        ReleaseSRWLockExclusive(&g_mailboxLock);
        return false;
    }
    if (!g_mailbox.asynchronous) {
        ReleaseSRWLockExclusive(&g_mailboxLock);
        AcquireSRWLockExclusive(&g_mailboxPresentLock);
        AcquireSRWLockExclusive(&g_mailboxLock);
        *result = g_mailbox.proxy != nullptr ? PresentMailboxSynchronously(flags)
                                             : g_originalPresent(swapChain, 0, flags);
        ReleaseSRWLockExclusive(&g_mailboxLock);
        ReleaseSRWLockExclusive(&g_mailboxPresentLock);
        return true;
    }
    MailboxSlot* oldest = &g_mailbox.slots[0];
    for (MailboxSlot& slot : g_mailbox.slots) {
        if (slot.sequence < oldest->sequence) {
            oldest = &slot;
        }
    }
    g_mailbox.context->CopyResource(oldest->texture, g_mailbox.proxy);
    oldest->qpc = start;
    oldest->sequence = ++g_mailbox.sequence;
    // Frames in flight: wait for the frame two before this one to finish on
    // the GPU, as Present's own queue limit would.
    ID3D11Query* current = g_mailbox.queries[g_mailbox.frameIndex % kMailboxQueryCount];
    g_mailbox.context->End(current);
    ID3D11Query* waitFor = g_mailbox.frameIndex >= kMailboxQueryCount - 1
        ? g_mailbox.queries[(g_mailbox.frameIndex + 1) % kMailboxQueryCount]
        : nullptr;
    ++g_mailbox.frameIndex;
    ID3D11DeviceContext* context = g_mailbox.context;
    context->AddRef();
    if (waitFor != nullptr) {
        waitFor->AddRef();
    }
    ReleaseSRWLockExclusive(&g_mailboxLock);
    SetEvent(g_mailboxEvent);
    if (waitFor != nullptr) {
        const std::uint64_t waitStart = ReadPerformanceCounter();
        const std::uint64_t limit = waitStart + QpcFrequency() / 4;
        BOOL done = FALSE;
        while (context->GetData(waitFor, &done, sizeof(done), 0) == S_FALSE &&
               ReadPerformanceCounter() < limit) {
            SwitchToThread();
        }
        g_mailboxThrottleTicks.fetch_add(ReadPerformanceCounter() - waitStart,
                                         std::memory_order_relaxed);
        waitFor->Release();
    }
    context->Release();
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 3) {
        Log("PresentMode=3: game-thread present %llu queued (thread %lu).",
            static_cast<unsigned long long>(g_mailboxGameFrames.load() + 1),
            GetCurrentThreadId());
    }
    g_mailboxGameFrames.fetch_add(1, std::memory_order_relaxed);
    g_mailboxGameTicks.fetch_add(ReadPerformanceCounter() - start, std::memory_order_relaxed);
    *result = S_OK;
    return true;
}

std::uint64_t MailboxRefreshPeriod(HWND window) {
    static DwmGetCompositionTimingInfoFn timing = [] {
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        return dwm != nullptr ? reinterpret_cast<DwmGetCompositionTimingInfoFn>(
                                    GetProcAddress(dwm, "DwmGetCompositionTimingInfo"))
                              : nullptr;
    }();
    DWM_TIMING_INFO info{};
    info.cbSize = sizeof(info);
    if (timing != nullptr && SUCCEEDED(timing(nullptr, &info)) && info.qpcRefreshPeriod > 0) {
        return info.qpcRefreshPeriod;
    }
    (void)window;
    return QpcFrequency() / 60;
}

void WaitUntilQpc(HANDLE timer, std::uint64_t target) {
    for (;;) {
        const std::uint64_t now = ReadPerformanceCounter();
        if (now >= target) {
            return;
        }
        const std::uint64_t remaining = target - now;
        const std::uint64_t spin = QpcFrequency() / 2000;  // last 0.5 ms
        if (remaining > spin && timer != nullptr) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>((remaining - spin) * 10000000ull /
                                                  QpcFrequency());
            if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
                WaitForSingleObject(timer, 50);
                continue;
            }
        }
        SwitchToThread();
    }
}

DWORD WINAPI MailboxPresentThread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    std::uint64_t period = MailboxRefreshPeriod(nullptr);
    std::uint64_t periodChecked = ReadPerformanceCounter();
    std::uint64_t lastPresent = 0;
    std::uint64_t lastShownSequence = 0;
    std::uint64_t lastShownQpc = 0;
    std::uint64_t statsStart = ReadPerformanceCounter();
    std::uint64_t presents = 0, presentTicks = 0, presentMax = 0, spacingError = 0;
    std::uint64_t skipped = 0;
    int failures = 0;
    Log("PresentMode=3: present thread started; refresh period %.3f ms.",
        1000.0 * static_cast<double>(period) / static_cast<double>(QpcFrequency()));
    for (;;) {
        WaitForSingleObject(g_mailboxEvent, 50);
        const std::uint64_t frequency = QpcFrequency();
        if (ReadPerformanceCounter() - periodChecked > frequency * 2) {
            period = MailboxRefreshPeriod(nullptr);
            periodChecked = ReadPerformanceCounter();
        }
        if (g_mailboxShuttingDown.load(std::memory_order_acquire)) {
            return 0;
        }
        for (;;) {  // Present while new frames are pending.
            AcquireSRWLockExclusive(&g_mailboxPresentLock);
            if (g_mailboxShuttingDown.load(std::memory_order_acquire)) {
                ReleaseSRWLockExclusive(&g_mailboxPresentLock);
                return 0;
            }
            AcquireSRWLockShared(&g_mailboxLock);
            const bool ready = g_mailbox.asynchronous && g_mailbox.proxy != nullptr &&
                               g_mailbox.sequence > lastShownSequence;
            ReleaseSRWLockShared(&g_mailboxLock);
            if (!ready) {
                ReleaseSRWLockExclusive(&g_mailboxPresentLock);
                break;
            }
            // At most one present per refresh period.
            if (lastPresent != 0) {
                WaitUntilQpc(timer, lastPresent + period);
            }
            AcquireSRWLockExclusive(&g_mailboxLock);
            if (!g_mailbox.asynchronous || g_mailbox.proxy == nullptr) {
                ReleaseSRWLockExclusive(&g_mailboxLock);
                ReleaseSRWLockExclusive(&g_mailboxPresentLock);
                break;
            }
            MailboxSlot* newest = nullptr;
            for (MailboxSlot& slot : g_mailbox.slots) {
                if (slot.sequence > lastShownSequence &&
                    (newest == nullptr || slot.sequence > newest->sequence)) {
                    newest = &slot;
                }
            }
            MailboxSlot* chosen = newest;
            if (newest != nullptr && lastShownQpc != 0 &&
                newest->qpc - lastShownQpc < 2 * period) {
                // Above the refresh rate: the frame closest to one period after
                // the last shown one keeps the shown frames evenly spaced.
                const std::uint64_t target = lastShownQpc + period;
                std::uint64_t best = ~0ull;
                for (MailboxSlot& slot : g_mailbox.slots) {
                    if (slot.sequence <= lastShownSequence) {
                        continue;
                    }
                    const std::uint64_t error =
                        slot.qpc > target ? slot.qpc - target : target - slot.qpc;
                    if (error < best || (error == best && slot.sequence > chosen->sequence)) {
                        best = error;
                        chosen = &slot;
                    }
                }
            }
            if (chosen == nullptr) {
                ReleaseSRWLockExclusive(&g_mailboxLock);
                ReleaseSRWLockExclusive(&g_mailboxPresentLock);
                break;
            }
            for (MailboxSlot& slot : g_mailbox.slots) {
                if (slot.sequence > lastShownSequence && slot.sequence < chosen->sequence) {
                    ++skipped;
                }
            }
            if (lastShownQpc != 0) {
                const std::uint64_t spacing = chosen->qpc - lastShownQpc;
                spacingError += spacing > period ? spacing - period : period - spacing;
            }
            lastShownSequence = chosen->sequence;
            lastShownQpc = chosen->qpc;
            // Overlays that hook the real Present (Steam, NVIDIA capture) set
            // pipeline state on the immediate context and restore it; holding
            // the device's multithread lock across the copy and Present keeps
            // the game thread's draws from interleaving with that state.
            ID3D11Multithread* multithread = g_mailbox.multithread;
            multithread->Enter();
            g_mailbox.context->CopyResource(g_mailbox.realBuffer, chosen->texture);
            IDXGISwapChain* swapChain = g_mailbox.swapChain;
            ReleaseSRWLockExclusive(&g_mailboxLock);
            const std::uint64_t before = ReadPerformanceCounter();
            const HRESULT result = g_originalPresent(swapChain, 0, 0);
            const std::uint64_t after = ReadPerformanceCounter();
            multithread->Leave();
            lastPresent = before;
            static int loggedPresents = 0;
            if (loggedPresents++ < 3) {
                Log("PresentMode=3: present thread Present #%d returned 0x%08lX in %.3f ms.",
                    loggedPresents, static_cast<unsigned long>(result),
                    1000.0 * static_cast<double>(after - before) /
                        static_cast<double>(QpcFrequency()));
            }
            ++presents;
            presentTicks += after - before;
            presentMax = std::max(presentMax, after - before);
            if (FAILED(result) || result == DXGI_STATUS_OCCLUDED) {
                if (FAILED(result) && ++failures <= 4) {
                    Log("PresentMode=3: present thread's Present returned 0x%08lX; the game "
                        "thread presents from now on.", static_cast<unsigned long>(result));
                }
                if (FAILED(result)) {
                    AcquireSRWLockExclusive(&g_mailboxLock);
                    g_mailbox.asynchronous = false;
                    ReleaseSRWLockExclusive(&g_mailboxLock);
                }
            }
            ReleaseSRWLockExclusive(&g_mailboxPresentLock);
        }
        const std::uint64_t now = ReadPerformanceCounter();
        if (now - statsStart >= QpcFrequency() * 5) {
            const double seconds =
                static_cast<double>(now - statsStart) / static_cast<double>(QpcFrequency());
            const double toMs = 1000.0 / static_cast<double>(QpcFrequency());
            const std::uint64_t gameFrames = g_mailboxGameFrames.exchange(0);
            const std::uint64_t gameTicks = g_mailboxGameTicks.exchange(0);
            const std::uint64_t throttleTicks = g_mailboxThrottleTicks.exchange(0);
            if (gameFrames != 0 || presents != 0) {
                Log("PresentMode=3 %.1fs: game %.1f FPS, shown %.1f FPS (refresh %.1f Hz), "
                    "skipped %llu; game-thread present %.3f ms avg (throttle wait %.3f ms); "
                    "real Present %.3f ms avg, %.3f ms max; shown-frame spacing error %.3f "
                    "ms avg.",
                    seconds, gameFrames / seconds, presents / seconds,
                    static_cast<double>(QpcFrequency()) / static_cast<double>(period),
                    static_cast<unsigned long long>(skipped),
                    gameFrames ? gameTicks * toMs / gameFrames : 0.0,
                    gameFrames ? throttleTicks * toMs / gameFrames : 0.0,
                    presents ? presentTicks * toMs / presents : 0.0, presentMax * toMs,
                    presents > 1 ? spacingError * toMs / (presents - 1) : 0.0);
            }
            statsStart = now;
            presents = presentTicks = presentMax = spacingError = skipped = 0;
        }
    }
}

// Takes over a newly created swap chain. Releases the previous one first.
void MailboxAdopt(IDXGISwapChain* swapChain) {
    AcquireSRWLockExclusive(&g_mailboxPresentLock);
    AcquireSRWLockExclusive(&g_mailboxLock);
    g_mailboxSwapChain.store(nullptr, std::memory_order_release);
    ReleaseMailboxResources();
    ReleaseOverlayObject(g_mailbox.multithread);
    ReleaseOverlayObject(g_mailbox.context);
    ReleaseOverlayObject(g_mailbox.device);
    ReleaseOverlayObject(g_mailbox.swapChain);
    bool ok = SUCCEEDED(swapChain->GetDevice(__uuidof(ID3D11Device),
                                             reinterpret_cast<void**>(&g_mailbox.device)));
    if (ok) {
        g_mailbox.device->GetImmediateContext(&g_mailbox.context);
        ok = SUCCEEDED(g_mailbox.context->QueryInterface(
            __uuidof(ID3D11Multithread), reinterpret_cast<void**>(&g_mailbox.multithread)));
    }
    if (ok) {
        g_mailbox.multithread->SetMultithreadProtected(TRUE);
        HookMailboxDeviceViews(g_mailbox.device);
        void** vtable = *reinterpret_cast<void***>(swapChain);
        void* original = nullptr;
        if (g_originalGetBuffer == nullptr &&
            ReplaceSwapChainSlot(vtable, kSwapChainGetBufferSlot,
                                 reinterpret_cast<const void*>(&HookGetBuffer), &original)) {
            g_originalGetBuffer = reinterpret_cast<GetBufferFn>(original);
        }
        if (g_originalResizeBuffers == nullptr &&
            ReplaceSwapChainSlot(vtable, kSwapChainResizeBuffersSlot,
                                 reinterpret_cast<const void*>(&HookResizeBuffers),
                                 &original)) {
            g_originalResizeBuffers = reinterpret_cast<ResizeBuffersFn>(original);
        }
        if (g_originalPresent == nullptr &&
            ReplaceSwapChainSlot(vtable, kSwapChainPresentSlot,
                                 reinterpret_cast<const void*>(&HookPresent), &original)) {
            g_originalPresent = reinterpret_cast<PresentFn>(original);
            IDXGISwapChain1* swapChain1 = nullptr;
            if (SUCCEEDED(swapChain->QueryInterface(__uuidof(IDXGISwapChain1),
                                                    reinterpret_cast<void**>(&swapChain1)))) {
                void** vtable1 = *reinterpret_cast<void***>(swapChain1);
                if (ReplaceSwapChainSlot(vtable1, kSwapChainPresent1Slot,
                                         reinterpret_cast<const void*>(&HookPresent1),
                                         &original)) {
                    g_originalPresent1 = reinterpret_cast<Present1Fn>(original);
                }
                swapChain1->Release();
            }
        }
        ok = g_originalGetBuffer != nullptr && g_originalResizeBuffers != nullptr &&
             g_originalPresent != nullptr;
    }
    if (ok) {
        swapChain->AddRef();
        g_mailbox.swapChain = swapChain;
        ok = CreateMailboxResources();
        g_mailboxSwapChain.store(swapChain, std::memory_order_release);
    } else {
        Log("PresentMode=3: unable to take over the swap chain (device, multithread or "
            "vtable); presenting normally.");
        ReleaseOverlayObject(g_mailbox.multithread);
        ReleaseOverlayObject(g_mailbox.context);
        ReleaseOverlayObject(g_mailbox.device);
    }
    ReleaseSRWLockExclusive(&g_mailboxLock);
    ReleaseSRWLockExclusive(&g_mailboxPresentLock);
    if (ok && !g_mailboxThreadStarted.exchange(true)) {
        g_mailboxEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE thread = CreateThread(nullptr, 0, MailboxPresentThread, nullptr, 0, nullptr);
        if (thread != nullptr) {
            CloseHandle(thread);
        }
    }
}

bool MailboxRefused() {
    static const bool refused = [] {
        const bool frameGeneration = LumaFrameGenerationEnabled();
        if (frameGeneration) {
            Log("PresentMode=3: not engaged, because Luma frame generation is enabled "
                "(ReShade.ini [Luma] FrameGen=1) and owns presentation.");
        }
        return frameGeneration;
    }();
    return refused;
}

HRESULT MailboxCreateSwapChain(IDXGIFactory* factory, IUnknown* device,
                               DXGI_SWAP_CHAIN_DESC* description, IDXGISwapChain** swapChain) {
    const HRESULT result = g_originalCreateSwapChain(factory, device, description, swapChain);
    if (FAILED(result) || swapChain == nullptr || *swapChain == nullptr ||
        description == nullptr || MailboxRefused()) {
        return result;
    }
    if (description->SampleDesc.Count != 1) {
        Log("PresentMode=3: multisampled swap chain left alone.");
        return result;
    }
    Log("PresentMode=3: game created %ux%u swap chain (swap effect %u, %u buffers, format "
        "%u, flags 0x%X, %s).", description->BufferDesc.Width, description->BufferDesc.Height,
        static_cast<unsigned>(description->SwapEffect), description->BufferCount,
        static_cast<unsigned>(description->BufferDesc.Format), description->Flags,
        description->Windowed ? "windowed" : "exclusive fullscreen");
    MailboxAdopt(*swapChain);
    return result;
}

HRESULT MailboxCreateSwapChainForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND window,
                                      const DXGI_SWAP_CHAIN_DESC1* description,
                                      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
                                      IDXGIOutput* output, IDXGISwapChain1** swapChain) {
    const HRESULT result = g_originalCreateSwapChainForHwnd(factory, device, window, description,
                                                            fullscreen, output, swapChain);
    if (FAILED(result) || swapChain == nullptr || *swapChain == nullptr ||
        description == nullptr || MailboxRefused() || description->SampleDesc.Count != 1) {
        return result;
    }
    Log("PresentMode=3: game created %ux%u swap chain (ForHwnd, swap effect %u, %u buffers, "
        "format %u).", description->Width, description->Height,
        static_cast<unsigned>(description->SwapEffect), description->BufferCount,
        static_cast<unsigned>(description->Format));
    MailboxAdopt(*swapChain);
    return result;
}

// ---------------------------------------------------------------------------
// PresentMode=4: paced present on the game thread.
//
// PresentMode=3's own present thread showed that Luma (and overlays) run code
// inside the real Present that is not safe off the game thread. Here every
// real Present stays on the game thread: the game renders uncapped, and its
// Present is forwarded at most once per DWM refresh period on a fixed
// schedule; frames in between return S_OK without presenting (with the blt
// swap chain the next frame simply overwrites the back buffer). Because the
// forwarded Present never outruns the display, it does not block, so the game
// is no longer held to the refresh rate. An event query per frame keeps at
// most 2 frames in flight on the GPU, the job Present's blocking did. Below
// the refresh rate every frame is presented (G-Sync keeps working).
// Exclusive fullscreen is left alone. Game thread only, so no locking.
// ---------------------------------------------------------------------------

struct PacedPresentState {
    IDXGISwapChain* swapChain = nullptr;  // identity only
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    std::array<ID3D11Query*, 3> queries{};
    std::uint64_t frameIndex = 0;
    std::uint64_t nextDue = 0;
    std::uint64_t period = 0;
    std::uint64_t periodChecked = 0;
    std::uint64_t windowedChecked = 0;
    bool windowed = true;
    bool usable = false;
    std::uint64_t statsStart = 0, frames = 0, presents = 0, throttleTicks = 0;
    std::uint64_t lastPresent = 0, spacingError = 0, spacingCount = 0;
    std::uint64_t lastFrame = 0, frameInterval = 0;
    std::uint64_t readoutStart = 0, readoutFrames = 0, readoutShown = 0;
    // Undo record for a forwarded Present that came back still drawing.
    std::uint64_t previousDue = 0, previousLastPresent = 0, previousSpacingError = 0;
    bool previousCounted = false;
    std::uint64_t stillDrawing = 0, presentTicks = 0, presentMax = 0;
};
PacedPresentState g_paced;

HRESULT PacedPresentForward(IDXGISwapChain* swapChain, UINT flags, bool present1,
                            const DXGI_PRESENT_PARAMETERS* parameters) {
    if (!g_paced.usable || !g_paced.windowed || swapChain != g_paced.swapChain) {
        return present1 && g_originalPresent1 != nullptr
            ? g_originalPresent1(static_cast<IDXGISwapChain1*>(swapChain), 0, flags,
                                 parameters)
            : g_originalPresent(swapChain, 0, flags);
    }
    const UINT forwarded = flags | DXGI_PRESENT_DO_NOT_WAIT;
    const std::uint64_t before = ReadPerformanceCounter();
    HRESULT result =
        present1 && g_originalPresent1 != nullptr
            ? g_originalPresent1(static_cast<IDXGISwapChain1*>(swapChain), 0, forwarded,
                                 parameters)
            : g_originalPresent(swapChain, 0, forwarded);
    const std::uint64_t took = ReadPerformanceCounter() - before;
    g_paced.presentTicks += took;
    g_paced.presentMax = std::max(g_paced.presentMax, took);
    if (result == DXGI_ERROR_WAS_STILL_DRAWING) {
        // The display queue is full: drop this frame and present the next.
        g_paced.nextDue = g_paced.previousDue;
        g_paced.lastPresent = g_paced.previousLastPresent;
        if (g_paced.previousCounted) {
            g_paced.spacingError = g_paced.previousSpacingError;
            --g_paced.spacingCount;
        }
        --g_paced.presents;
        ++g_paced.stillDrawing;
        return S_OK;
    }
    return result;
}

void ReleasePacedPresentState() {
    for (ID3D11Query*& query : g_paced.queries) {
        ReleaseOverlayObject(query);
    }
    ReleaseOverlayObject(g_paced.context);
    ReleaseOverlayObject(g_paced.device);
    g_paced.usable = false;
}

bool PacedPresentSkip(IDXGISwapChain* swapChain, UINT flags) {
    if ((flags & DXGI_PRESENT_TEST) != 0 || swapChain == nullptr) {
        return false;
    }
    const std::uint64_t frequency = QpcFrequency();
    const std::uint64_t now = ReadPerformanceCounter();
    if (swapChain != g_paced.swapChain) {
        ReleasePacedPresentState();
        g_paced.swapChain = swapChain;
        g_paced.frameIndex = 0;
        g_paced.nextDue = 0;
        g_paced.lastFrame = 0;
        g_paced.frameInterval = 0;
        g_paced.windowedChecked = 0;
        g_paced.periodChecked = 0;
        g_paced.statsStart = now;
        bool ok = SUCCEEDED(swapChain->GetDevice(__uuidof(ID3D11Device),
                                                 reinterpret_cast<void**>(&g_paced.device)));
        if (ok) {
            g_paced.device->GetImmediateContext(&g_paced.context);
            D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
            for (ID3D11Query*& slot : g_paced.queries) {
                ok = ok && SUCCEEDED(g_paced.device->CreateQuery(&query, &slot));
            }
        }
        g_paced.usable = ok;
        Log(ok ? "PresentMode=4: pacing swap chain %p on the game thread."
               : "PresentMode=4: unable to set up pacing for swap chain %p; presenting "
                 "normally.", static_cast<void*>(swapChain));
    }
    if (!g_paced.usable) {
        return false;
    }
    if (g_paced.windowedChecked == 0 || now - g_paced.windowedChecked > frequency) {
        DXGI_SWAP_CHAIN_DESC description{};  // GetDesc, not GetFullscreenState (deadlock)
        g_paced.windowed = SUCCEEDED(swapChain->GetDesc(&description)) && description.Windowed;
        g_paced.windowedChecked = now;
    }
    if (!g_paced.windowed) {
        return false;
    }
    if (g_paced.periodChecked == 0 || now - g_paced.periodChecked > frequency * 2) {
        // PresentPacingHz is re-read every 2 s so it can be tuned in game.
        wchar_t iniPath[MAX_PATH]{};
        BuildSiblingPath(iniPath, MAX_PATH, L"d2-high-fps-fix.ini");
        const int pacingHz = std::max(0, std::min(1000, static_cast<int>(
            GetPrivateProfileIntW(L"Fix", L"PresentPacingHz", 0, iniPath))));
        const bool readout = GetPrivateProfileIntW(L"Fix", L"FpsReadout", 0, iniPath) != 0;
        if (readout != g_fpsReadout) {
            Log("PresentMode=4: FpsReadout=%d.", readout ? 1 : 0);
            g_fpsReadout = readout;
        }
        const bool testPresent =
            GetPrivateProfileIntW(L"Fix", L"SkippedTestPresent", 0, iniPath) != 0;
        if (testPresent != g_skippedTestPresent) {
            Log("PresentMode=4: SkippedTestPresent=%d.", testPresent ? 1 : 0);
            g_skippedTestPresent = testPresent;
        }
        if (pacingHz != g_presentPacingHz) {
            Log("PresentMode=4: PresentPacingHz changed from %d to %d.", g_presentPacingHz,
                pacingHz);
            g_presentPacingHz = pacingHz;
        }
        g_paced.period = g_presentPacingHz > 0 ? frequency / static_cast<std::uint64_t>(g_presentPacingHz)
                                               : MailboxRefreshPeriod(nullptr);
        g_paced.periodChecked = now;
    }
    // Frames in flight: wait for the frame two before this one.
    ID3D11Query* current = g_paced.queries[g_paced.frameIndex % g_paced.queries.size()];
    g_paced.context->End(current);
    if (g_paced.frameIndex >= g_paced.queries.size() - 1) {
        ID3D11Query* waitFor =
            g_paced.queries[(g_paced.frameIndex + 1) % g_paced.queries.size()];
        const std::uint64_t waitStart = ReadPerformanceCounter();
        const std::uint64_t limit = waitStart + frequency / 4;
        BOOL done = FALSE;
        while (g_paced.context->GetData(waitFor, &done, sizeof(done), 0) == S_FALSE &&
               ReadPerformanceCounter() < limit) {
            SwitchToThread();
        }
        g_paced.throttleTicks += ReadPerformanceCounter() - waitStart;
    }
    ++g_paced.frameIndex;
    ++g_paced.frames;
    const std::uint64_t decided = ReadPerformanceCounter();
    // Smoothed game frame interval. A frame is presented if it arrives within
    // half a frame interval before its due slot: at or below the refresh rate
    // every frame is then presented (a strict "due or later" rule drops a
    // frame whenever the phase drifts, which shows up as flicker), and above
    // it each slot still gets the frame closest to it.
    if (g_paced.lastFrame != 0) {
        const std::uint64_t interval = decided - g_paced.lastFrame;
        g_paced.frameInterval = g_paced.frameInterval == 0
            ? interval
            : (g_paced.frameInterval * 7 + interval) / 8;
    }
    g_paced.lastFrame = decided;
    const std::uint64_t early = std::min(g_paced.frameInterval / 2, g_paced.period / 2);
    const bool present = decided + early >= g_paced.nextDue;
    if (present) {
        g_paced.previousDue = g_paced.nextDue;
        g_paced.previousLastPresent = g_paced.lastPresent;
        g_paced.previousSpacingError = g_paced.spacingError;
        g_paced.previousCounted = g_paced.lastPresent != 0;
        // Keep a fixed cadence; resynchronize after a stall.
        g_paced.nextDue = decided > g_paced.nextDue && decided - g_paced.nextDue > g_paced.period
            ? decided + g_paced.period
            : g_paced.nextDue + g_paced.period;
        if (g_paced.lastPresent != 0) {
            const std::uint64_t spacing = decided - g_paced.lastPresent;
            g_paced.spacingError +=
                spacing > g_paced.period ? spacing - g_paced.period : g_paced.period - spacing;
            ++g_paced.spacingCount;
        }
        g_paced.lastPresent = decided;
        ++g_paced.presents;
    }
    // Readout counters over half-second windows.
    ++g_paced.readoutFrames;
    if (present) {
        ++g_paced.readoutShown;
    }
    if (g_paced.readoutStart == 0) {
        g_paced.readoutStart = decided;
    } else if (decided - g_paced.readoutStart >= frequency / 2) {
        const double seconds = static_cast<double>(decided - g_paced.readoutStart) /
                               static_cast<double>(frequency);
        g_readoutRenderedFps.store(static_cast<int>(g_paced.readoutFrames / seconds + 0.5));
        g_readoutShownFps.store(static_cast<int>(g_paced.readoutShown / seconds + 0.5));
        g_paced.readoutStart = decided;
        g_paced.readoutFrames = g_paced.readoutShown = 0;
    }
    if (decided - g_paced.statsStart >= frequency * 5) {
        const double seconds = static_cast<double>(decided - g_paced.statsStart) /
                               static_cast<double>(frequency);
        const double toMs = 1000.0 / static_cast<double>(frequency);
        const std::uint64_t attempts = g_paced.presents + g_paced.stillDrawing;
        Log("PresentMode=4 %.1fs: game %.1f FPS, shown %.1f FPS (refresh %.1f Hz), %llu "
            "presents found the queue busy; Present %.3f ms avg, %.3f ms max; throttle "
            "wait %.3f ms/frame; shown-frame spacing error %.3f ms avg.",
            seconds, g_paced.frames / seconds, g_paced.presents / seconds,
            static_cast<double>(frequency) / static_cast<double>(g_paced.period),
            static_cast<unsigned long long>(g_paced.stillDrawing),
            attempts ? g_paced.presentTicks * toMs / attempts : 0.0, g_paced.presentMax * toMs,
            g_paced.frames ? g_paced.throttleTicks * toMs / g_paced.frames : 0.0,
            g_paced.spacingCount ? g_paced.spacingError * toMs / g_paced.spacingCount : 0.0);
        g_paced.statsStart = decided;
        g_paced.frames = g_paced.presents = g_paced.throttleTicks = 0;
        g_paced.spacingError = g_paced.spacingCount = 0;
        g_paced.stillDrawing = g_paced.presentTicks = g_paced.presentMax = 0;
    }
    return !present;
}

HRESULT MailboxResizeBuffers(IDXGISwapChain* swapChain, UINT bufferCount, UINT width,
                             UINT height, DXGI_FORMAT format, UINT flags) {
    AcquireSRWLockExclusive(&g_mailboxPresentLock);
    AcquireSRWLockExclusive(&g_mailboxLock);
    // Callers released their proxy references; the real buffer is only ours.
    ReleaseMailboxResources();
    const HRESULT result =
        g_originalResizeBuffers(swapChain, bufferCount, width, height, format, flags);
    if (SUCCEEDED(result)) {
        CreateMailboxResources();
    } else {
        Log("PresentMode=3: ResizeBuffers(%u, %ux%u, format %u) failed with 0x%08lX.",
            bufferCount, width, height, static_cast<unsigned>(format),
            static_cast<unsigned long>(result));
    }
    ReleaseSRWLockExclusive(&g_mailboxLock);
    ReleaseSRWLockExclusive(&g_mailboxPresentLock);
    return result;
}

bool InstallShadowCasterBuildHooks() {
    if (!g_interpolateShadowTransforms) {
        Log("Shadow-transform interpolation is disabled by configuration.");
        return false;
    }
    const std::array<HookSiteLayout, 2>& sites = g_layout->shadowCasterBuild;
    std::array<unsigned char*, 2> entries{};
    const std::array<const void*, 2> hooks = {
        reinterpret_cast<const void*>(&HookShadowCasterBuildA),
        reinterpret_cast<const void*>(&HookShadowCasterBuildB),
    };
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const HookSiteLayout& site = sites[index];
        entries[index] = reinterpret_cast<unsigned char*>(
            g_executableBase + site.rva);
        if (memcmp(entries[index], site.bytes.data(), site.length) != 0) {
            Log("Shadow caster-build entry %llu bytes do not match; shadow "
                "transforms were not installed.",
                static_cast<unsigned long long>(index));
            return false;
        }
        auto* trampoline = static_cast<unsigned char*>(VirtualAlloc(
            nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT,
            PAGE_EXECUTE_READWRITE));
        if (trampoline == nullptr) {
            for (void* allocation : g_shadowCasterBuildTrampolines) {
                if (allocation != nullptr) {
                    VirtualFree(allocation, 0, MEM_RELEASE);
                }
            }
            g_shadowCasterBuildTrampolines = {};
            Log("Unable to allocate shadow caster-build trampolines; shadow "
                "transforms were not installed.");
            return false;
        }
        memcpy(trampoline, entries[index], site.length);
        WriteAbsoluteIndirectJump(trampoline + site.length,
                                  entries[index] + site.length);
        FlushInstructionCache(GetCurrentProcess(), trampoline,
                              site.length + kAbsoluteJumpLength);
        g_shadowCasterBuildTrampolines[index] = trampoline;
    }

    const std::size_t protectedLength = static_cast<std::size_t>(
        entries.back() - entries.front()) + sites.back().length;
    DWORD oldProtection = 0;
    if (!VirtualProtect(entries.front(), protectedLength,
                        PAGE_EXECUTE_READWRITE, &oldProtection)) {
        for (void* allocation : g_shadowCasterBuildTrampolines) {
            VirtualFree(allocation, 0, MEM_RELEASE);
        }
        g_shadowCasterBuildTrampolines = {};
        Log("VirtualProtect failed for shadow caster-build entries; shadow "
            "transforms were not installed.");
        return false;
    }
    g_originalShadowCasterBuildA = reinterpret_cast<ShadowCasterBuildFnA>(
        g_shadowCasterBuildTrampolines[0]);
    g_originalShadowCasterBuildB = reinterpret_cast<ShadowCasterBuildFnB>(
        g_shadowCasterBuildTrampolines[1]);
    for (std::size_t index = 0; index < entries.size(); ++index) {
        unsigned char patch[kMaximumHookLength]{};
        memset(patch, 0x90, sizeof(patch));
        WriteAbsoluteIndirectJump(patch, hooks[index]);
        memcpy(entries[index], patch, sites[index].length);
    }
    FlushInstructionCache(GetCurrentProcess(), entries.front(),
                          protectedLength);
    DWORD ignored = 0;
    VirtualProtect(entries.front(), protectedLength, oldProtection, &ignored);

    Log("Installed coherent renderer-only shadow caster-list proxies at build "
        "RVAs 0x%llX and 0x%llX.",
        static_cast<unsigned long long>(sites[0].rva),
        static_cast<unsigned long long>(sites[1].rva));
    return true;
}

// Makes the mouse-look scaler read the simulation timer's delta in place of
// the real frame time: `mov rax,[rcx]; call [rax+0xE0]` becomes
// `lea rax,[rcx+clock+0xC8]` plus a two-byte nop.
bool InstallMouseLookDeltaPatch() {
    if (!g_stabilizeMouseSensitivity) {
        return false;
    }

    auto* site = reinterpret_cast<unsigned char*>(
        g_executableBase + g_layout->mouseLookDeltaSiteRva);
    if (memcmp(site, kExpectedMouseLookDeltaSite, sizeof(kExpectedMouseLookDeltaSite)) != 0) {
        Log("Mouse-look delta bytes do not match; mouse stabilization was not installed.");
        return false;
    }

    const std::uint32_t displacement =
        static_cast<std::uint32_t>(kClockOffset + kSimulationTimerDeltaOffset);
    unsigned char patch[kMouseLookDeltaPatchLength] = {0x48, 0x8D, 0x81};
    memcpy(patch + 3, &displacement, sizeof(displacement));
    patch[7] = 0x66;
    patch[8] = 0x90;

    unsigned char* entry = site + kMouseLookDeltaPatchOffset;
    DWORD oldProtection = 0;
    if (!VirtualProtect(entry, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtection)) {
        Log("VirtualProtect failed at the mouse-look delta read; mouse stabilization "
            "was not installed.");
        return false;
    }
    memcpy(entry, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(patch), oldProtection, &ignored);
    g_mouseLookDeltaPatched = true;

    Log("Installed mouse-look simulation-delta scaling at RVA 0x%llX.",
        static_cast<unsigned long long>(g_layout->mouseLookDeltaSiteRva +
                                        kMouseLookDeltaPatchOffset));
    return true;
}

bool InstallRenderModelGpuCopyHook() {
    if (!g_stabilizeFirstPersonHands && !g_interpolateWorldTransforms &&
        !g_interpolateCinematicTransforms) {
        Log("Renderer model GPU-copy features are disabled by configuration.");
        return false;
    }

    auto* entry = reinterpret_cast<unsigned char*>(
        g_executableBase + g_layout->renderModelGpuCopy.rva);
    const std::size_t hookLength = g_layout->renderModelGpuCopy.length;
    if (memcmp(entry, g_layout->renderModelGpuCopy.bytes.data(), hookLength) != 0) {
        Log("Renderer GPU-copy bytes do not match; renderer model features were not installed.");
        return false;
    }

    const std::size_t trampolineSize = hookLength + kAbsoluteJumpLength;
    auto* trampoline = AllocateHookTrampoline();
    if (trampoline == nullptr) {
        Log("Unable to allocate the renderer GPU-copy trampoline; "
            "hands stabilization was not installed.");
        return false;
    }
    memcpy(trampoline, entry, hookLength);
    WriteAbsoluteIndirectJump(trampoline + hookLength, entry + hookLength);
    FlushInstructionCache(GetCurrentProcess(), trampoline, trampolineSize);

    unsigned char patch[kMaximumHookLength]{};
    memset(patch, 0x90, hookLength);
    WriteAbsoluteIndirectJump(patch,
                              reinterpret_cast<const void*>(&HookRenderModelGpuCopy));

    DWORD oldProtection = 0;
    if (!VirtualProtect(entry, hookLength, PAGE_EXECUTE_READWRITE, &oldProtection)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        Log("VirtualProtect failed at the renderer GPU-copy boundary; "
            "renderer model features were not installed.");
        return false;
    }
    g_originalRenderModelGpuCopy = reinterpret_cast<RenderModelGpuCopyFn>(trampoline);
    g_renderModelGpuCopyTrampoline = trampoline;
    RegisterTrampolineUnwind(trampoline, entry, "GPU-copy");
    memcpy(entry, patch, hookLength);
    FlushInstructionCache(GetCurrentProcess(), entry, hookLength);
    DWORD ignored = 0;
    VirtualProtect(entry, hookLength, oldProtection, &ignored);

    Log("Installed renderer model GPU-copy hook at RVA 0x%llX "
        "(first-person roots=%u, world transforms=%u, cinematic transforms=%u).",
        static_cast<unsigned long long>(g_layout->renderModelGpuCopy.rva),
        g_stabilizeFirstPersonHands ? 1U : 0U,
        g_interpolateWorldTransforms ? 1U : 0U,
        g_interpolateCinematicTransforms ? 1U : 0U);
    return true;
}

bool InstallSkinnedPoseUploadHook() {
    if (!g_interpolateWorldSkeletons &&
        !g_interpolateFirstPersonSkeletons &&
        !g_interpolateCinematicSkeletons) {
        Log("Skeletal interpolation is disabled by configuration.");
        return false;
    }

    auto* entry = reinterpret_cast<unsigned char*>(
        g_executableBase + g_layout->skinnedPoseUpload.rva);
    const std::size_t hookLength = g_layout->skinnedPoseUpload.length;
    if (memcmp(entry, g_layout->skinnedPoseUpload.bytes.data(), hookLength) != 0) {
        Log("Skinned-pose upload bytes do not match; skeletal interpolation "
            "was not installed.");
        return false;
    }

    const std::size_t trampolineSize = hookLength + kAbsoluteJumpLength;
    auto* trampoline = AllocateHookTrampoline();
    if (trampoline == nullptr) {
        Log("Unable to allocate the skinned-pose upload trampoline; skeletal "
            "interpolation was not installed.");
        return false;
    }
    memcpy(trampoline, entry, hookLength);
    WriteAbsoluteIndirectJump(trampoline + hookLength, entry + hookLength);
    FlushInstructionCache(GetCurrentProcess(), trampoline, trampolineSize);

    unsigned char patch[kMaximumHookLength]{};
    memset(patch, 0x90, hookLength);
    WriteAbsoluteIndirectJump(patch,
                              reinterpret_cast<const void*>(&HookSkinnedPoseUpload));

    DWORD oldProtection = 0;
    if (!VirtualProtect(entry, hookLength, PAGE_EXECUTE_READWRITE,
                        &oldProtection)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        Log("VirtualProtect failed at the skinned-pose upload boundary; skeletal "
            "interpolation was not installed.");
        return false;
    }
    g_originalSkinnedPoseUpload =
        reinterpret_cast<SkinnedPoseUploadFn>(trampoline);
    g_skinnedPoseUploadTrampoline = trampoline;
    RegisterTrampolineUnwind(trampoline, entry, "pose-upload");
    memcpy(entry, patch, hookLength);
    FlushInstructionCache(GetCurrentProcess(), entry, hookLength);
    DWORD ignored = 0;
    VirtualProtect(entry, hookLength, oldProtection, &ignored);

    Log("Installed experimental skeletal hook at pose-upload RVA 0x%llX "
        "(first-person=%u, world=%u, cinematic=%u); CPU poses remain unmodified and "
        "presentation palettes are substituted only during synchronous GPU "
        "upload.",
        static_cast<unsigned long long>(g_layout->skinnedPoseUpload.rva),
        g_interpolateFirstPersonSkeletons ? 1U : 0U,
        g_interpolateWorldSkeletons ? 1U : 0U,
        g_interpolateCinematicSkeletons ? 1U : 0U);
    return true;
}

bool InstallHook() {
    ExecutableImageLayout image{};
    if (!ReadExecutableImageLayout(image) ||
        !ValidateViewCopyCallRelationship(image)) {
        Log("Renderer view-copy site changed after preflight; patch not installed.");
        return false;
    }

    auto* callsite = reinterpret_cast<unsigned char*>(g_executableBase + g_layout->copyCallsiteRva);
    g_originalCopyView = reinterpret_cast<CopyViewFn>(g_executableBase + g_layout->copyViewRva);
    g_relay = AllocateRelayNear(reinterpret_cast<std::uintptr_t>(callsite));
    if (g_relay == nullptr) {
        Log("Unable to allocate a relay within rel32 range; patch not installed.");
        return false;
    }

    unsigned char relayCode[12] = {0x48, 0xB8};
    const std::uintptr_t hookAddress = reinterpret_cast<std::uintptr_t>(&HookCopyView);
    memcpy(relayCode + 2, &hookAddress, sizeof(hookAddress));
    relayCode[10] = 0xFF;
    relayCode[11] = 0xE0;
    memcpy(g_relay, relayCode, sizeof(relayCode));
    FlushInstructionCache(GetCurrentProcess(), g_relay, sizeof(relayCode));

    const std::int64_t displacement64 =
        reinterpret_cast<std::uintptr_t>(g_relay) -
        (reinterpret_cast<std::uintptr_t>(callsite) + 5);
    if (displacement64 < std::numeric_limits<std::int32_t>::min() ||
        displacement64 > std::numeric_limits<std::int32_t>::max()) {
        Log("Allocated relay is outside rel32 range; patch not installed.");
        return false;
    }
    const std::int32_t displacement = static_cast<std::int32_t>(displacement64);
    unsigned char patch[5] = {0xE8};
    memcpy(patch + 1, &displacement, sizeof(displacement));

    DWORD oldProtection = 0;
    if (!VirtualProtect(callsite, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtection)) {
        Log("VirtualProtect failed at the view-copy call site; patch not installed.");
        return false;
    }
    memcpy(callsite, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), callsite, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(callsite, sizeof(patch), oldProtection, &ignored);

    Log("Installed Dishonored 2 high-FPS camera hook at RVA 0x%llX; F10 toggles it.",
        static_cast<unsigned long long>(g_layout->copyCallsiteRva));
    return true;
}

// DevGUI keeps its own text drawer (0x784A0: this, x, y, scale, const float*
// color, const char* text, int alignment), separate from the stripped debug
// DrawString; every string it is given during the DevGUI pass is recorded for
// the D3D11 replay.
constexpr std::uintptr_t kSteamDevGuiTextRva = 0x784A0;
constexpr std::size_t kSteamDevGuiTextHookLength = 18;
constexpr unsigned char kSteamDevGuiTextBytes[kSteamDevGuiTextHookLength] = {
    0x48, 0x8B, 0xC4,
    0xF3, 0x0F, 0x11, 0x50, 0x18,
    0x55, 0x56, 0x57,
    0x48, 0x81, 0xEC, 0x20, 0x01, 0x00, 0x00,
};
// Two extra stack arguments are forwarded untouched in case a caller passes more.
using DevGuiTextFn = std::uint64_t(__fastcall*)(void*, float, float, float, const float*,
                                                const char*, std::uint64_t, std::uint64_t,
                                                std::uint64_t);
DevGuiTextFn g_originalDevGuiText = nullptr;

extern "C" std::uint64_t __fastcall HookDevGuiText(void* self, float x, float y, float scale,
                                                   const float* color, const char* text,
                                                   std::uint64_t seventh, std::uint64_t eighth,
                                                   std::uint64_t ninth) {
    RecordDevGuiText(x, y, scale, color, text, static_cast<int>(seventh));
    return g_originalDevGuiText(self, x, y, scale, color, text, seventh, eighth, ninth);
}

// The DevGUI pass, hooked only to mark DevGUI frames for the replay above.
constexpr std::uintptr_t kSteamDevGuiPassRva = 0x8989F0;
constexpr std::size_t kSteamDevGuiPassHookLength = 18;
constexpr unsigned char kSteamDevGuiPassBytes[kSteamDevGuiPassHookLength] = {
    0x40, 0x57,
    0x48, 0x81, 0xEC, 0x60, 0x05, 0x00, 0x00,
    0x48, 0xC7, 0x44, 0x24, 0x30, 0xFE, 0xFF, 0xFF, 0xFF,
};
using DevGuiPassFn = void*(__fastcall*)(void*);
DevGuiPassFn g_originalDevGuiPass = nullptr;

extern "C" void* __fastcall HookDevGuiPass(void* self) {
    g_inDevGuiPass = true;
    void* context = g_originalDevGuiPass(self);
    g_inDevGuiPass = false;
    PublishDevGuiText();
    return context;
}

// The devgui cvar (Steam): 0 off, 1 on, 2 on with the key legend.
constexpr std::uintptr_t kSteamDevGuiCvarRva = 0x39A4FE0;
constexpr char kDevGuiCvarName[] = "devgui";

// Returns the devgui cvar after checking its name, or null.
unsigned char* FindDevGuiCvar() {
    if (g_layout != &kSteamLayout || g_originalDevGuiPass == nullptr) {
        return nullptr;
    }
    auto* cvar = reinterpret_cast<unsigned char*>(g_executableBase + kSteamDevGuiCvarRva);
    const char* name = nullptr;
    memcpy(&name, cvar + kCVarNameOffset, sizeof(name));
    if (name == nullptr || !IsReadableMemory(name, sizeof(kDevGuiCvarName)) ||
        memcmp(name, kDevGuiCvarName, sizeof(kDevGuiCvarName)) != 0) {
        return nullptr;
    }
    return cvar;
}

void SetDevGuiCvar(unsigned char* cvar, LONG value) {
    *reinterpret_cast<volatile float*>(cvar + kCVarFloatOffset) = static_cast<float>(value);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(cvar + kCVarIntegerOffset), value);
}

void ToggleDevGui() {
    unsigned char* cvar = FindDevGuiCvar();
    if (cvar == nullptr) {
        PlayToggleCue(ToggleCue::Unavailable);
        Log("Ctrl+F10: the devgui cvar was not found.");
        return;
    }
    LONG current = 0;
    memcpy(&current, cvar + kCVarIntegerOffset, sizeof(current));
    const LONG value = current > 0 ? 0 : 2;
    if (value != 0 && RunPauseMenuDevGuiAction()) {
        Log("Ctrl+F10: ran the pause menu's own DevGUI action.");
        return;  // it closed the pause menu and opened DevGUI
    }
    SetDevGuiCvar(cvar, value);
    PlayToggleCue(value != 0 ? ToggleCue::On : ToggleCue::Off);
    Log("Ctrl+F10: DevGUI %s.", value != 0 ? "opened (devgui 2)" : "closed (devgui 0)");
}

bool InstallInlineHook(std::uintptr_t rva, const unsigned char* expected, std::size_t length,
                       const void* hook, void** original, const char* description) {
    auto* entry = reinterpret_cast<unsigned char*>(g_executableBase + rva);
    if (memcmp(entry, expected, length) != 0) {
        Log("%s hook bytes do not match; not installed.", description);
        return false;
    }
    auto* trampoline = AllocateHookTrampoline();
    if (trampoline == nullptr) {
        return false;
    }
    memcpy(trampoline, entry, length);
    WriteAbsoluteIndirectJump(trampoline + length, entry + length);
    FlushInstructionCache(GetCurrentProcess(), trampoline, length + 14);
    unsigned char patch[kMaximumHookLength];
    memset(patch, 0x90, sizeof(patch));
    WriteAbsoluteIndirectJump(patch, hook);
    DWORD oldProtection = 0;
    if (!VirtualProtect(entry, length, PAGE_EXECUTE_READWRITE, &oldProtection)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    *original = trampoline;
    RegisterTrampolineUnwind(trampoline, entry, description);
    memcpy(entry, patch, length);
    FlushInstructionCache(GetCurrentProcess(), entry, length);
    DWORD ignored = 0;
    VirtualProtect(entry, length, oldProtection, &ignored);
    Log("Installed the %s hook at RVA 0x%llX.", description,
        static_cast<unsigned long long>(rva));
    return true;
}

// ---------------------------------------------------------------------------
// CameraCutLog: log-only detection of camera cuts, to validate engine signals
// before frame generation and DLSS SR resets depend on them (Steam only).
// See camera-cut-findings.md. Signals:
//   view    the active view (HookCopyView source) changed: camera source switch
//   flag    m_justTeleported (per-view render object +0xBCFC) set at the entry
//           of the per-view update 0x374E40 (it is cleared inside)
//   teleport idEntity::Teleport_r 0x87D200 on the player (managed slot 0)
//   mode    arkCpntPlayerCamera::SetTargetMode 0x7F43B9 (blend in r8d bits)
//   guess   what the 60 degree / 10 m per-frame test would say
// Every line carries the presentation serial so signals can be lined up.
// ---------------------------------------------------------------------------

bool g_cameraCutLog = false;

constexpr std::uintptr_t kSteamTeleportRva = 0x87D200;
constexpr unsigned char kSteamTeleportBytes[] = {
    0x48, 0x8B, 0xC4, 0x44, 0x88, 0x48, 0x20, 0x48, 0x89, 0x50, 0x10, 0x55, 0x56, 0x57,
};
constexpr std::uintptr_t kSteamViewUpdateRva = 0x374E40;
constexpr unsigned char kSteamViewUpdateBytes[] = {
    0x48, 0x8B, 0xC4, 0x4C, 0x89, 0x40, 0x18, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56,
};
// 9 bytes into SetTargetMode, after `cmp edx,12h; je` (mode 18 returns early).
constexpr std::uintptr_t kSteamSetTargetModeRva = 0x7F43B9;
constexpr unsigned char kSteamSetTargetModeBytes[] = {
    0x48, 0x89, 0x6C, 0x24, 0x20, 0x44, 0x89, 0x44, 0x24, 0x18, 0x56, 0x48, 0x83, 0xEC, 0x20,
};
constexpr std::size_t kViewJustTeleportedOffset = 0xBCFC;
constexpr std::size_t kGameManagedObjectsOffset = 0x3130B0;
constexpr std::uintptr_t kSteamPlayerVtableRva = 0x1C5E428;
constexpr std::size_t kEntityOriginOffset = 0x300;
constexpr std::size_t kPlayerCameraCurrentModeOffset = 0x25200;
constexpr std::size_t kPlayerCameraTargetModeOffset = 0x25204;
constexpr double kCutGuessDotLimit = 0.5;          // 60 degrees
// 10 m, assuming a game unit is an inch (unverified); travel is logged in units.
constexpr double kCutGuessTravelLimit = 10.0 / 0.0254;
constexpr int kCameraCutLogLimit = 4000;

using TeleportFn = void(__fastcall*)(void*, const float*, const float*, bool, int);
using ViewUpdateFn = void(__fastcall*)(void*, void*, void*, void*);
using SetTargetModeFn = void(__fastcall*)(void*, int, std::uint32_t);
TeleportFn g_originalTeleport = nullptr;
ViewUpdateFn g_originalViewUpdate = nullptr;
SetTargetModeFn g_originalSetTargetMode = nullptr;
std::atomic<int> g_cameraCutLines{0};

template <typename... Arguments>
void LogCameraCut(const char* format, Arguments... arguments) {
    if (g_cameraCutLines.fetch_add(1, std::memory_order_relaxed) >= kCameraCutLogLimit) {
        return;
    }
    Log(format, arguments...);
}

unsigned long long CutSerial() {
    return static_cast<unsigned long long>(g_presentationSerial.load(std::memory_order_acquire));
}

void* ReadPlayerEntity() {
    auto* game = *reinterpret_cast<unsigned char**>(g_executableBase + g_layout->gamePointerRva);
    if (game == nullptr || *reinterpret_cast<std::uintptr_t*>(game) !=
                               g_executableBase + g_layout->gameVtable.rva) {
        return nullptr;
    }
    void* player = nullptr;
    memcpy(&player, game + kGameManagedObjectsOffset, sizeof(player));
    return player;
}

// Main thread, from HookCopyView: raw = the tick camera before prediction.
const void* g_cutLastSource = nullptr;
Transform g_cutLastCamera{};
bool g_cutHasCamera = false;

void NoteCameraCutCopyView(const void* source, const Transform& raw) {
    if (!g_cameraCutLog) {
        return;
    }
    if (g_cutHasCamera) {
        if (source != g_cutLastSource) {
            LogCameraCut("CameraCut view: serial %llu, active view %p -> %p.", CutSerial(),
                         g_cutLastSource, source);
        }
        const double dx = raw.origin.x - g_cutLastCamera.origin.x;
        const double dy = raw.origin.y - g_cutLastCamera.origin.y;
        const double dz = raw.origin.z - g_cutLastCamera.origin.z;
        const double travel = std::sqrt(dx * dx + dy * dy + dz * dz);
        const double dot = static_cast<double>(raw.axis[0]) * g_cutLastCamera.axis[0] +
                           static_cast<double>(raw.axis[1]) * g_cutLastCamera.axis[1] +
                           static_cast<double>(raw.axis[2]) * g_cutLastCamera.axis[2];
        if (dot < kCutGuessDotLimit || travel > kCutGuessTravelLimit) {
            LogCameraCut("CameraCut guess: serial %llu, turn %.1f deg, travel %.1f units.",
                         CutSerial(),
                         std::acos(std::max(-1.0, std::min(1.0, dot))) * 180.0 / kPi, travel);
        }
    }
    g_cutLastSource = source;
    g_cutLastCamera = raw;
    g_cutHasCamera = true;
}

extern "C" void __fastcall HookTeleport(void* entity, const float* position, const float* axis,
                                        bool flag, int depth) {
    if (g_teleportLog && entity != nullptr) {
        RecordTeleport(entity, depth);
        LogTeleportCall(entity, position, depth,
                        reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
    }
    if (g_cameraCutLog && depth == 0 && entity != nullptr && position != nullptr && entity == ReadPlayerEntity()) {
        float target[3]{};
        float before[3]{};
        memcpy(target, position, sizeof(target));
        memcpy(before, static_cast<const unsigned char*>(entity) + kEntityOriginOffset,
               sizeof(before));
        std::uintptr_t vtable = 0;
        memcpy(&vtable, entity, sizeof(vtable));
        const double dx = target[0] - before[0];
        const double dy = target[1] - before[1];
        const double dz = target[2] - before[2];
        const std::uintptr_t caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
        LogCameraCut("CameraCut teleport: serial %llu, player%s moved %.1f units, flag %d, "
                     "caller RVA 0x%llX, thread %lu.",
                     CutSerial(),
                     vtable == g_executableBase + kSteamPlayerVtableRva ? "" : " (other vtable)",
                     std::sqrt(dx * dx + dy * dy + dz * dz), flag ? 1 : 0,
                     static_cast<unsigned long long>(caller >= g_executableBase
                                                         ? caller - g_executableBase
                                                         : 0),
                     static_cast<unsigned long>(GetCurrentThreadId()));
    }
    g_originalTeleport(entity, position, axis, flag, depth);
}

extern "C" void __fastcall HookViewUpdate(void* view, void* argument2, void* argument3,
                                          void* argument4) {
    if (view != nullptr &&
        static_cast<const unsigned char*>(view)[kViewJustTeleportedOffset] != 0) {
        LogCameraCut("CameraCut flag: serial %llu, m_justTeleported set on view %p.",
                     CutSerial(), view);
    }
    g_originalViewUpdate(view, argument2, argument3, argument4);
}

extern "C" void __fastcall HookSetTargetMode(void* camera, int mode, std::uint32_t blendBits) {
    float blend = 0.0f;
    memcpy(&blend, &blendBits, sizeof(blend));
    if (camera != nullptr) {
        std::int32_t current = 0;
        std::int32_t target = 0;
        memcpy(&current, static_cast<const unsigned char*>(camera) +
                             kPlayerCameraCurrentModeOffset, sizeof(current));
        memcpy(&target, static_cast<const unsigned char*>(camera) +
                            kPlayerCameraTargetModeOffset, sizeof(target));
        const std::uintptr_t caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
        LogCameraCut("CameraCut mode: serial %llu, camera %p mode %d -> %d (target was %d), "
                     "blend %.3f, caller RVA 0x%llX.",
                     CutSerial(), camera, current, mode, target, blend,
                     static_cast<unsigned long long>(caller >= g_executableBase
                                                         ? caller - g_executableBase
                                                         : 0));
    }
    g_originalSetTargetMode(camera, mode, blendBits);
}

void InstallCameraCutLogHooks() {
    if (!(g_cameraCutLog || g_teleportLog) || g_layout != &kSteamLayout) {
        return;
    }
    void* original = nullptr;
    if (InstallInlineHook(kSteamTeleportRva, kSteamTeleportBytes, sizeof(kSteamTeleportBytes),
                          reinterpret_cast<const void*>(&HookTeleport), &original,
                          "teleport")) {
        g_originalTeleport = reinterpret_cast<TeleportFn>(original);
        if (g_teleportLog) {
            Log("TeleportLog: recording idEntity::Teleport_r and checking every jump "
                "threshold hit against it (log only).");
        }
    }
    if (!g_cameraCutLog) {
        return;
    }
    if (InstallInlineHook(kSteamViewUpdateRva, kSteamViewUpdateBytes,
                          sizeof(kSteamViewUpdateBytes),
                          reinterpret_cast<const void*>(&HookViewUpdate), &original,
                          "camera-cut view update")) {
        g_originalViewUpdate = reinterpret_cast<ViewUpdateFn>(original);
    }
    if (InstallInlineHook(kSteamSetTargetModeRva, kSteamSetTargetModeBytes,
                          sizeof(kSteamSetTargetModeBytes),
                          reinterpret_cast<const void*>(&HookSetTargetMode), &original,
                          "camera-cut camera mode")) {
        g_originalSetTargetMode = reinterpret_cast<SetTargetModeFn>(original);
    }
    Log("CameraCutLog: logging camera-cut signals (view, flag, teleport, mode, guess).");
}

// ---------------------------------------------------------------------------
// Model lifetime (ModelLifetimeHooks). The base render-model destructor
// 0x233FF0 (every model class ends in it) records each freed model, and
// FreeWorld 0x239790 / the world destructor 0x238380 mark a whole world gone.
// The flush hook then forgets every freed model before anything is read again,
// so a freed address that comes back as a new model (often at the same handle,
// since AddModel takes the lowest free slot) is never mistaken for the old one.
// A same-map load keeps the world object and refills it, which the world
// pointer alone cannot see. See lifetime-findings.md. Steam only, and required
// by source-level transforms. A model freed on a thread other than the flush
// thread is logged as an error: purging only after the flush would be too late
// for it.
// ---------------------------------------------------------------------------

std::atomic<bool> g_modelLifetimeInstalled{false};

constexpr std::uintptr_t kSteamModelBaseDestructorRva = 0x233FF0;
constexpr unsigned char kSteamModelBaseDestructorBytes[] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30,
    0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
};
constexpr std::uintptr_t kSteamFreeWorldRva = 0x239790;
constexpr unsigned char kSteamFreeWorldBytes[] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x40,
    0x48, 0xC7, 0x44, 0x24, 0x30, 0xFE, 0xFF, 0xFF, 0xFF,
};
constexpr std::uintptr_t kSteamWorldDestructorRva = 0x238380;
constexpr unsigned char kSteamWorldDestructorBytes[] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x40,
    0x48, 0xC7, 0x44, 0x24, 0x30, 0xFE, 0xFF, 0xFF, 0xFF,
};

using ThisCallFn = void*(__fastcall*)(void*);
ThisCallFn g_originalModelBaseDestructor = nullptr;
ThisCallFn g_originalFreeWorld = nullptr;
ThisCallFn g_originalWorldDestructor = nullptr;

SRWLOCK g_freedModelsLock = SRWLOCK_INIT;
std::vector<void*> g_freedModels;        // since the last purge, any thread
std::vector<void*> g_freedModelsScratch;  // flush thread
std::atomic<std::uint64_t> g_worldFreeSerial{0};
std::uint64_t g_worldFreeSerialSeen = 0;  // flush thread
std::atomic<std::uint64_t> g_freedModelCount{0};

// Threads seen freeing registered models, for the log.
SRWLOCK g_freeThreadsLock = SRWLOCK_INIT;
std::array<DWORD, 16> g_freeThreads{};

void NoteModelFreeThread(void* model, void* world) {
    const DWORD thread = GetCurrentThreadId();
    const DWORD flushThread = g_sourceFlushThreadId.load(std::memory_order_relaxed);
    bool first = false;
    AcquireSRWLockExclusive(&g_freeThreadsLock);
    if (std::find(g_freeThreads.begin(), g_freeThreads.end(), thread) == g_freeThreads.end()) {
        const auto empty = std::find(g_freeThreads.begin(), g_freeThreads.end(), DWORD{0});
        if (empty != g_freeThreads.end()) {
            *empty = thread;
            first = true;
        }
    }
    ReleaseSRWLockExclusive(&g_freeThreadsLock);
    if (!first) {
        return;
    }
    if (flushThread != 0 && thread != flushThread) {
        Log("ERROR: render model %p of world %p freed on thread %lu, not the flush thread "
            "%lu; frees on this thread are not covered by the flush-time purge.",
            model, world, static_cast<unsigned long>(thread),
            static_cast<unsigned long>(flushThread));
    } else {
        Log("Render models are freed on thread %lu (flush thread %lu).",
            static_cast<unsigned long>(thread), static_cast<unsigned long>(flushThread));
    }
}

extern "C" void* __fastcall HookModelBaseDestructor(void* model) {
    // Only models a world registered matter: those can sit in our tables.
    void* world = nullptr;
    memcpy(&world, static_cast<unsigned char*>(model) + kRenderModelWorldOffset, sizeof(world));
    if (world != nullptr && g_modelLifetimeInstalled.load(std::memory_order_acquire)) {
        AcquireSRWLockExclusive(&g_freedModelsLock);
        g_freedModels.push_back(model);
        ReleaseSRWLockExclusive(&g_freedModelsLock);
        g_freedModelCount.fetch_add(1, std::memory_order_relaxed);
        NoteModelFreeThread(model, world);
    }
    return g_originalModelBaseDestructor(model);
}

void NoteWorldFreed(void* world, const char* what) {
    // Entries recorded under the old generation are ignored from now on
    // (dirty list, screen placements); tracks are dropped at the next flush.
    ForgetSourceWorld(world);
    g_sourceWorldGeneration.fetch_add(1, std::memory_order_acq_rel);
    g_worldFreeSerial.fetch_add(1, std::memory_order_acq_rel);
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 64) {
        Log("Render world %p: %s; every model of it is forgotten (generation %llu).", world,
            what, static_cast<unsigned long long>(g_sourceWorldGeneration.load()));
    }
    if (g_cameraCutLog) {
        LogCameraCut("CameraCut world: serial %llu, %s on world %p.", CutSerial(), what, world);
    }
}

extern "C" void* __fastcall HookFreeWorld(void* world) {
    ReleaseSlowMotionBeforeWorldFree();
    NoteWorldFreed(world, "FreeWorld");
    return g_originalFreeWorld(world);
}

extern "C" void* __fastcall HookWorldDestructor(void* world) {
    NoteWorldFreed(world, "destructor");
    return g_originalWorldDestructor(world);
}

// True when model was freed since the last purge. Any thread.
bool ModelFreedSincePurge(const void* model) {
    if (!g_modelLifetimeInstalled.load(std::memory_order_acquire)) {
        return false;
    }
    AcquireSRWLockShared(&g_freedModelsLock);
    const bool freed = std::find(g_freedModels.begin(), g_freedModels.end(), model) !=
                       g_freedModels.end();
    ReleaseSRWLockShared(&g_freedModelsLock);
    return freed;
}

void ForgetRenderWorldExportModels(const std::vector<void*>& freedSorted);

// Flush thread, right after the engine flush (which deletes the models it
// retired) and before anything stored is read again. Returns true when a whole
// render world was freed since the last call.
bool PurgeFreedModels() {
    if (!g_modelLifetimeInstalled.load(std::memory_order_acquire)) {
        return false;
    }
    const std::uint64_t worldFrees = g_worldFreeSerial.load(std::memory_order_acquire);
    const bool worldFreed = worldFrees != g_worldFreeSerialSeen;
    if (worldFreed) {
        g_worldFreeSerialSeen = worldFrees;
        std::uint64_t dropped = 0;
        for (std::uint32_t index : g_sourceActive) {
            SourceTrack& track = g_sourceTracks[index];
            if (track.model != nullptr) {
                track = {};
                ++dropped;
                ++g_sourceCounters.deadTracks;
            }
        }
        CompactSourceTrackList();
        ClearScreenParticleState("render world freed");
        Log("Render world freed: forgot %llu tracks.", static_cast<unsigned long long>(dropped));
    }
    g_freedModelsScratch.clear();
    AcquireSRWLockExclusive(&g_freedModelsLock);
    g_freedModelsScratch.swap(g_freedModels);
    ReleaseSRWLockExclusive(&g_freedModelsLock);
    if (g_freedModelsScratch.empty()) {
        return worldFreed;
    }
    std::sort(g_freedModelsScratch.begin(), g_freedModelsScratch.end());
    g_freedModelsScratch.erase(
        std::unique(g_freedModelsScratch.begin(), g_freedModelsScratch.end()),
        g_freedModelsScratch.end());
    const auto freed = [](const void* model) {
        return std::binary_search(g_freedModelsScratch.begin(), g_freedModelsScratch.end(),
                                  const_cast<void*>(model));
    };
    bool compact = false;
    for (std::uint32_t index : g_sourceActive) {
        SourceTrack& track = g_sourceTracks[index];
        if (track.model != nullptr && freed(track.model)) {
            track = {};  // freed: never written back or read
            ++g_sourceCounters.deadTracks;
            compact = true;
        }
    }
    if (compact) {
        CompactSourceTrackList();
    }
    AcquireSRWLockExclusive(&g_sourceDirtyLock);
    g_sourceDirty.erase(std::remove_if(g_sourceDirty.begin(), g_sourceDirty.end(),
                                       [&](const SourceDirtyEntry& entry) {
                                           return freed(entry.model);
                                       }),
                        g_sourceDirty.end());
    ReleaseSRWLockExclusive(&g_sourceDirtyLock);
    AcquireSRWLockExclusive(&g_screenPlacementLock);
    for (ScreenParticlePlacement& placement : g_screenPlacements) {
        if (placement.model != nullptr && freed(placement.model)) {
            placement = ScreenParticlePlacement{};
        }
    }
    ReleaseSRWLockExclusive(&g_screenPlacementLock);
    // Models the particle hook saw: RegisterScreenParticleModels reads them
    // later in this flush.
    AcquireSRWLockExclusive(&g_screenParticleLock);
    for (ScreenParticleEntry& entry : g_screenParticles) {
        if (entry.model != nullptr && freed(entry.model)) {
            entry = ScreenParticleEntry{};
        }
    }
    ReleaseSRWLockExclusive(&g_screenParticleLock);
    ForgetRenderWorldExportModels(g_freedModelsScratch);
    return worldFreed;
}

// All three hooks or none: a missing one would leave a free path uncovered.
// Called by InstallSourceLevelHooks before its own hooks go live.
bool InstallModelLifetimeHooks() {
    if (g_modelLifetimeInstalled.load(std::memory_order_acquire)) {
        return true;
    }
    if (g_layout != &kSteamLayout) {
        Log("Model lifetime hooks are only mapped for the Steam build.");
        return false;
    }
    void* destructor = nullptr;
    void* freeWorld = nullptr;
    void* worldDestructor = nullptr;
    if (!InstallInlineHook(kSteamModelBaseDestructorRva, kSteamModelBaseDestructorBytes,
                           sizeof(kSteamModelBaseDestructorBytes),
                           reinterpret_cast<const void*>(&HookModelBaseDestructor), &destructor,
                           "render-model destructor") ||
        !InstallInlineHook(kSteamFreeWorldRva, kSteamFreeWorldBytes, sizeof(kSteamFreeWorldBytes),
                           reinterpret_cast<const void*>(&HookFreeWorld), &freeWorld,
                           "render-world FreeWorld") ||
        !InstallInlineHook(kSteamWorldDestructorRva, kSteamWorldDestructorBytes,
                           sizeof(kSteamWorldDestructorBytes),
                           reinterpret_cast<const void*>(&HookWorldDestructor), &worldDestructor,
                           "render-world destructor")) {
        // A hook that did go in calls through its trampoline; with the flag off
        // it only forwards.
        if (destructor != nullptr) {
            g_originalModelBaseDestructor = reinterpret_cast<ThisCallFn>(destructor);
        }
        if (freeWorld != nullptr) {
            g_originalFreeWorld = reinterpret_cast<ThisCallFn>(freeWorld);
        }
        return false;
    }
    g_originalModelBaseDestructor = reinterpret_cast<ThisCallFn>(destructor);
    g_originalFreeWorld = reinterpret_cast<ThisCallFn>(freeWorld);
    g_originalWorldDestructor = reinterpret_cast<ThisCallFn>(worldDestructor);
    g_modelLifetimeInstalled.store(true, std::memory_order_release);
    Log("Model lifetime hooks installed (model destructor, FreeWorld, world destructor).");
    return true;
}


// Pause menu. Its DevGUI button is gone from the retail ActionScript, but the
// exe's "DevGUI" callback (0x78F140) still closes the pause state and runs
// devgui 1. The pause state's show method (vtable slot 0x1C61678 -> 0x78F170)
// is wrapped to remember the state object, and the game counts as sitting in
// the pause menu when it was shown after the last simulation tick. Ctrl+F10
// there runs that same callback with the remembered state, exactly as the
// restored Dev GUI button does.
constexpr std::uintptr_t kSteamPauseShowSlotRva = 0x1C61678;
constexpr std::uintptr_t kSteamPauseShowRva = 0x78F170;
constexpr unsigned char kSteamPauseDevGuiCallbackBytes[16] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x49, 0x08,
    0xBA, 0x01, 0x00, 0x00, 0x00, 0xE8, 0x5E, 0x94,
};
constexpr std::uintptr_t kSteamPauseDevGuiCallbackRva = 0x78F140;
using PauseShowFn = std::uint64_t(__fastcall*)(void*, void*, void*, void*);
PauseShowFn g_originalPauseShow = nullptr;
std::atomic<void*> g_pauseState{nullptr};
std::atomic<std::uint64_t> g_pauseShownCounter{0};
std::atomic<std::uint64_t> g_lastSimulationAdvanceCounter{0};
double g_lastSimulationTime = 0.0;

void NoteSimulationTime(double simulationTime) {
    if (simulationTime != g_lastSimulationTime) {
        g_lastSimulationTime = simulationTime;
        g_lastSimulationAdvanceCounter.store(ReadPerformanceCounter(),
                                             std::memory_order_relaxed);
    }
}

extern "C" std::uint64_t __fastcall HookPauseShow(void* state, void* second, void* third,
                                                  void* fourth) {
    g_pauseState.store(state, std::memory_order_relaxed);
    g_pauseShownCounter.store(ReadPerformanceCounter(), std::memory_order_relaxed);
    return g_originalPauseShow(state, second, third, fourth);
}

void ForgetPauseMenu() {
    g_pauseState.store(nullptr, std::memory_order_relaxed);
}

bool PauseMenuIsOpen() {
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const std::uint64_t now = ReadPerformanceCounter();
    const std::uint64_t lastTick = g_lastSimulationAdvanceCounter.load(std::memory_order_relaxed);
    return g_originalPauseShow != nullptr &&
           g_pauseState.load(std::memory_order_relaxed) != nullptr &&
           g_pauseShownCounter.load(std::memory_order_relaxed) > lastTick &&
           now - lastTick > static_cast<std::uint64_t>(frequency.QuadPart / 5);
}

extern bool g_pauseDevGuiCallbackHooked;

// Calls the exe's own "DevGUI" pause callback (through its hooked entry, so
// devgui is then set as for the button). False when the pause menu is not
// open or the callback hook is not installed.
bool RunPauseMenuDevGuiAction() {
    if (!PauseMenuIsOpen() || !g_pauseDevGuiCallbackHooked) {
        return false;
    }
    void* state = g_pauseState.load(std::memory_order_relaxed);
    if (state == nullptr || !IsReadableMemory(static_cast<unsigned char*>(state) + 8,
                                              sizeof(void*))) {
        return false;
    }
    using PauseDevGuiActionFn = std::uint64_t(__fastcall*)(void*, void*, void*, void*);
    reinterpret_cast<PauseDevGuiActionFn>(g_executableBase + kSteamPauseDevGuiCallbackRva)(
        state, nullptr, nullptr, nullptr);
    g_pauseShownCounter.store(0, std::memory_order_relaxed);
    return true;
}

bool InstallPauseMenuHook() {
    if (memcmp(reinterpret_cast<const void*>(g_executableBase + kSteamPauseDevGuiCallbackRva),
               kSteamPauseDevGuiCallbackBytes, sizeof(kSteamPauseDevGuiCallbackBytes)) != 0) {
        Log("Pause menu: DevGUI callback bytes do not match; Ctrl+F10 will not close it.");
        return false;
    }
    g_originalPauseShow = reinterpret_cast<PauseShowFn>(g_executableBase + kSteamPauseShowRva);
    if (!ReplaceVtableSlot(g_executableBase + kSteamPauseShowSlotRva,
                           g_executableBase + kSteamPauseShowRva,
                           reinterpret_cast<const void*>(&HookPauseShow))) {
        g_originalPauseShow = nullptr;
        Log("Pause menu: unable to replace the show slot; Ctrl+F10 will not close it.");
        return false;
    }
    Log("Pause menu: Ctrl+F10 in the pause menu closes it and opens DevGUI.");
    return true;
}

// Camera blood (Diagnostics/ForceBloodEffect, Alt+F10). The player FX
// manager's arkPlayerFXCameraBlood (vtable 0x1C3A6D8) plays m_bloodLightFx
// (decl +0x298) on ARK_MSG_DAMAGING when the player hurts a valid target, and
// m_bloodHeavyFx (decl +0x2A0) on ARK_MSG_ASSASSINATION_TARGET_KILLED. Both are
// "screen particle" FX whose emitter is placed each tick at the game camera
// plus pm_screenParticleOffset (3.2) along its forward axis. The toggle keeps
// the heavy effect playing by starting it again (same play call, 0x8120B0)
// whenever it is no longer alive (0x878C30); the instance is captured from the
// class's init slot and dropped by its shutdown slot.
constexpr std::uintptr_t kSteamCameraBloodVtableRva = 0x1C3A6D8;
constexpr std::uintptr_t kSteamCameraBloodInitRva = 0x680800;
constexpr std::uintptr_t kSteamCameraBloodShutdownRva = 0x6808B0;
constexpr std::uintptr_t kSteamFxPlayRva = 0x8120B0;
constexpr std::uintptr_t kSteamFxAliveRva = 0x878C30;
constexpr unsigned char kSteamFxPlayBytes[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C,
    0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57,
};
constexpr unsigned char kSteamFxAliveBytes[8] = {
    0x89, 0x54, 0x24, 0x10, 0x48, 0x83, 0xEC, 0x28,
};
constexpr std::size_t kCameraBloodFxComponentOffset = 0x10;
constexpr std::size_t kCameraBloodDeclOffset = 0x18;
constexpr std::size_t kCameraBloodHeavyIdOffset = 0x24;
constexpr std::size_t kCameraBloodHeavyDeclFieldOffset = 0x2A0;
using CameraBloodLifecycleFn = void(__fastcall*)(void*);
using FxPlayFn = std::int32_t*(__fastcall*)(void*, std::int32_t*, const void*);
using FxAliveFn = bool(__fastcall*)(void*, std::int32_t);
CameraBloodLifecycleFn g_originalCameraBloodInit = nullptr;
CameraBloodLifecycleFn g_originalCameraBloodShutdown = nullptr;
std::atomic<void*> g_cameraBlood{nullptr};
std::uint64_t g_lastForcedBloodCounter = 0;

extern "C" void __fastcall HookCameraBloodInit(void* self) {
    // A new player FX instance: models listed from the previous one are gone.
    ClearScreenParticleState("camera blood init");
    g_cameraBlood.store(self, std::memory_order_relaxed);
    g_originalCameraBloodInit(self);
}

extern "C" void __fastcall HookCameraBloodShutdown(void* self) {
    // The camera-blood particle systems (screen particles) are torn down with
    // the level; forget their models before they are freed.
    ClearScreenParticleState("camera blood shutdown");
    void* expected = self;
    g_cameraBlood.compare_exchange_strong(expected, nullptr, std::memory_order_relaxed);
    g_originalCameraBloodShutdown(self);
}

bool InstallCameraBloodHooks() {
    if (g_layout != &kSteamLayout ||
        memcmp(reinterpret_cast<const void*>(g_executableBase + kSteamFxPlayRva),
               kSteamFxPlayBytes, sizeof(kSteamFxPlayBytes)) != 0 ||
        memcmp(reinterpret_cast<const void*>(g_executableBase + kSteamFxAliveRva),
               kSteamFxAliveBytes, sizeof(kSteamFxAliveBytes)) != 0) {
        return false;
    }
    const std::uintptr_t vtable = g_executableBase + kSteamCameraBloodVtableRva;
    g_originalCameraBloodInit = reinterpret_cast<CameraBloodLifecycleFn>(
        g_executableBase + kSteamCameraBloodInitRva);
    g_originalCameraBloodShutdown = reinterpret_cast<CameraBloodLifecycleFn>(
        g_executableBase + kSteamCameraBloodShutdownRva);
    if (!ReplaceVtableSlot(vtable + 1 * sizeof(void*), g_executableBase + kSteamCameraBloodInitRva,
                           reinterpret_cast<const void*>(&HookCameraBloodInit))) {
        Log("Camera blood: init slot mismatch; ForceBloodEffect unavailable.");
        return false;
    }
    if (!ReplaceVtableSlot(vtable + 2 * sizeof(void*),
                           g_executableBase + kSteamCameraBloodShutdownRva,
                           reinterpret_cast<const void*>(&HookCameraBloodShutdown))) {
        ReplaceVtableSlot(vtable + 1 * sizeof(void*),
                          reinterpret_cast<std::uintptr_t>(&HookCameraBloodInit),
                          reinterpret_cast<const void*>(g_executableBase +
                                                        kSteamCameraBloodInitRva));
        Log("Camera blood: shutdown slot mismatch; ForceBloodEffect unavailable.");
        return false;
    }
    Log("Camera blood: hooked arkPlayerFXCameraBlood init/shutdown; Alt+F10 toggles "
        "ForceBloodEffect (now %s).",
        g_forceBloodEffect.load(std::memory_order_relaxed) ? "on" : "off");
    return true;
}

void ToggleForcedBloodEffect() {
    if (g_originalCameraBloodInit == nullptr) {
        PlayToggleCue(ToggleCue::Unavailable);
        return;
    }
    const bool now = !g_forceBloodEffect.load(std::memory_order_relaxed);
    g_forceBloodEffect.store(now, std::memory_order_relaxed);
    PlayToggleCue(now ? ToggleCue::On : ToggleCue::Off);
    Log("Alt+F10: ForceBloodEffect %s.", now ? "on" : "off");
}

// ---------------------------------------------------------------------------
// SlowMotionKey (diagnostics): the power wheel's time bend without the wheel.
// The wheel (arkGameLogicStatePowerwheel StartBendTime 0x4F7490 / StopBendTime
// 0x4F7530) pushes a request on the time-scale manager at gameLocal+0x1F52E8
// (0x80EB40: world and unbent scale, ease-in; lowest request wins) and pops it
// (0x80EDE0, ease-out). The key does the same push and pop, so only time
// slows: no UI, no player power-wheel state. Requests compose with the game's
// own; only our id is ever popped. Steam only, game thread (camera hook).
// See re-corpus notes/bend-time.md.
// ---------------------------------------------------------------------------
constexpr std::uintptr_t kSteamGameLocalPointerRva = 0x39A5290;
constexpr std::size_t kGameLocalTimeScaleManagerOffset = 0x1F52E8;
constexpr std::size_t kGameLocalLogicStateOffset = 0x1F7B90;
constexpr std::uintptr_t kSteamTimeScalePushRva = 0x80EB40;
constexpr std::uintptr_t kSteamTimeScalePopRva = 0x80EDE0;
constexpr std::uintptr_t kSteamBendTimeAllowedRva = 0x6482E0;

// Push(manager, &id, world, unbent, easeIn, flag); Pop(manager, id, easeOut), as
// the wheel calls them (0x4F74C7): floats take their positional slots (xmm2/3).
using TimeScalePushFn = void(__fastcall*)(void*, std::uint32_t*, float, float, float,
                                          std::uint8_t);
using TimeScalePopFn = void(__fastcall*)(void*, std::uint32_t, float);
using BendTimeAllowedFn = bool(__fastcall*)(void*);

bool g_slowMotionKeyWasDown = false;
bool g_slowMotionRequested = false;
std::uint32_t g_slowMotionRequestId = 0;
const void* g_slowMotionGameLocal = nullptr;
DWORD g_slowMotionThread = 0;

unsigned char* ReadGameLocal() {
    unsigned char* gameLocal = nullptr;
    memcpy(&gameLocal, reinterpret_cast<const void*>(g_executableBase + kSteamGameLocalPointerRva),
           sizeof(gameLocal));
    return gameLocal;
}

// Pops our request, as the wheel does whenever it closes. The game never tears
// a level down with the wheel's bend active, and a level ended with ours still
// pushed crashed at unload (2026-12-03, v49), so ours is popped as soon as the
// game stops allowing bends (menus, loads) and before a render world is freed.
void ReleaseSlowMotionRequest(const char* why) {
    if (!g_slowMotionRequested || GetCurrentThreadId() != g_slowMotionThread) {
        return;
    }
    unsigned char* gameLocal = ReadGameLocal();
    g_slowMotionRequested = false;
    if (gameLocal == nullptr || gameLocal != g_slowMotionGameLocal) {
        Log("SlowMotionKey: the game changed; request %u dropped with it.",
            g_slowMotionRequestId);
        return;
    }
    reinterpret_cast<TimeScalePopFn>(g_executableBase + kSteamTimeScalePopRva)(
        gameLocal + kGameLocalTimeScaleManagerOffset, g_slowMotionRequestId,
        g_slowMotionEaseOut);
    Log("SlowMotionKey: released time bend %u (%s).", g_slowMotionRequestId, why);
}

void ReleaseSlowMotionBeforeWorldFree() {
    if (g_slowMotionRequested) {
        ReleaseSlowMotionRequest("a render world is being freed");
    }
}

void UpdateSlowMotionKey() {
    if (g_slowMotionKey == 0 || g_layout != &kSteamLayout) {
        return;
    }
    unsigned char* gameLocal = ReadGameLocal();
    if (g_slowMotionRequested && gameLocal != g_slowMotionGameLocal) {
        // A load replaced the game (and its manager): our request went with it.
        ReleaseSlowMotionRequest("game changed");
    }
    if (g_slowMotionRequested &&
        !reinterpret_cast<BendTimeAllowedFn>(g_executableBase + kSteamBendTimeAllowedRva)(
            gameLocal + kGameLocalLogicStateOffset)) {
        ReleaseSlowMotionRequest("the game stopped allowing time bends");
        PlayToggleCue(ToggleCue::Off);
    }
    const bool down = (GetAsyncKeyState(g_slowMotionKey) & 0x8000) != 0;
    const bool pressed = down && !g_slowMotionKeyWasDown;
    g_slowMotionKeyWasDown = down;
    if (!pressed) {
        return;
    }
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) {
        // Comparison only: slow-motion presentation one tick behind (default)
        // or the old extrapolation.
        const bool now = !g_slowMotionPresentBehind.load(std::memory_order_relaxed);
        g_slowMotionPresentBehind.store(now, std::memory_order_relaxed);
        PlayToggleCue(now ? ToggleCue::On : ToggleCue::Off);
        Log("Ctrl+SlowMotionKey: slow-motion presentation %s.",
            now ? "one tick behind (interpolation)" : "at the current time (extrapolation)");
        return;
    }
    if (gameLocal == nullptr) {
        PlayToggleCue(ToggleCue::Unavailable);
        return;
    }
    void* manager = gameLocal + kGameLocalTimeScaleManagerOffset;
    if (g_slowMotionRequested) {
        reinterpret_cast<TimeScalePopFn>(g_executableBase + kSteamTimeScalePopRva)(
            manager, g_slowMotionRequestId, g_slowMotionEaseOut);
        g_slowMotionRequested = false;
        PlayToggleCue(ToggleCue::Off);
        Log("SlowMotionKey: released time bend %u (ease-out %.2f s, thread %lu).",
            g_slowMotionRequestId, g_slowMotionEaseOut, GetCurrentThreadId());
        return;
    }
    // StartBendTime's own gate: false while a blocking game-logic state runs.
    if (!reinterpret_cast<BendTimeAllowedFn>(g_executableBase + kSteamBendTimeAllowedRva)(
            gameLocal + kGameLocalLogicStateOffset)) {
        PlayToggleCue(ToggleCue::Unavailable);
        Log("SlowMotionKey: the game does not allow a time bend now.");
        return;
    }
    std::uint32_t id = 0;
    reinterpret_cast<TimeScalePushFn>(g_executableBase + kSteamTimeScalePushRva)(
        manager, &id, g_slowMotionWorldScale, g_slowMotionUnbentScale,
        g_slowMotionEaseIn, 0);
    g_slowMotionRequestId = id;
    g_slowMotionRequested = true;
    g_slowMotionGameLocal = gameLocal;
    g_slowMotionThread = GetCurrentThreadId();
    PlayToggleCue(ToggleCue::On);
    Log("SlowMotionKey: time bend %u on (world %.3f, unbent %.3f, ease-in %.2f s, thread %lu).",
        id, g_slowMotionWorldScale, g_slowMotionUnbentScale, g_slowMotionEaseIn,
        GetCurrentThreadId());
}

// Runs on the game thread (camera hook). Restarts the heavy camera blood at
// most every 250 ms while it is not alive.
void UpdateForcedBloodEffect() {
    if (!g_forceBloodEffect.load(std::memory_order_relaxed) ||
        g_originalCameraBloodInit == nullptr) {
        return;
    }
    auto* blood = static_cast<unsigned char*>(g_cameraBlood.load(std::memory_order_relaxed));
    if (blood == nullptr || !IsReadableMemory(blood, kCameraBloodHeavyIdOffset + 4)) {
        return;
    }
    // Shutdown clears the pointer; an object that went away without it, or
    // whose address was reused, no longer has the camera-blood vtable.
    std::uintptr_t bloodVtable = 0;
    memcpy(&bloodVtable, blood, sizeof(bloodVtable));
    if (bloodVtable != g_executableBase + kSteamCameraBloodVtableRva) {
        void* expected = blood;
        g_cameraBlood.compare_exchange_strong(expected, nullptr, std::memory_order_relaxed);
        return;
    }
    const std::uint64_t now = ReadPerformanceCounter();
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    if (now - g_lastForcedBloodCounter < static_cast<std::uint64_t>(frequency.QuadPart / 4)) {
        return;
    }
    g_lastForcedBloodCounter = now;
    void* fxComponent = nullptr;
    unsigned char* decl = nullptr;
    memcpy(&fxComponent, blood + kCameraBloodFxComponentOffset, sizeof(fxComponent));
    memcpy(&decl, blood + kCameraBloodDeclOffset, sizeof(decl));
    if (fxComponent == nullptr || decl == nullptr ||
        !IsReadableMemory(decl + kCameraBloodHeavyDeclFieldOffset, sizeof(void*))) {
        return;
    }
    void* heavyFx = nullptr;
    memcpy(&heavyFx, decl + kCameraBloodHeavyDeclFieldOffset, sizeof(heavyFx));
    if (heavyFx == nullptr) {
        return;
    }
    std::int32_t id = -1;
    memcpy(&id, blood + kCameraBloodHeavyIdOffset, sizeof(id));
    if (id != -1 && reinterpret_cast<FxAliveFn>(g_executableBase + kSteamFxAliveRva)(
                        nullptr, id)) {
        return;
    }
    std::int32_t started = -1;
    reinterpret_cast<FxPlayFn>(g_executableBase + kSteamFxPlayRva)(fxComponent, &started,
                                                                    heavyFx);
    memcpy(blood + kCameraBloodHeavyIdOffset, &started, sizeof(started));
}

// The exe's "DevGUI" pause callback (0x78F140): it closes the pause state and
// buffers the console command "devgui 1", which the retail command system
// does not apply (the cvar stays 0). After it runs, the plugin sets devgui to
// 2 itself. Its 4th instruction is a rel32 call, so the trampoline replays it
// as an absolute call.
constexpr std::uintptr_t kSteamPauseDevGuiCallbackEntryRva = 0x78F140;
constexpr unsigned char kSteamPauseDevGuiCallbackEntryBytes[18] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x49, 0x08, 0xBA, 0x01, 0x00, 0x00, 0x00,
    0xE8, 0x5E, 0x94, 0xFF, 0xFF,
};
using PauseCallbackFn = std::uint64_t(__fastcall*)(void*, void*, void*, void*);
PauseCallbackFn g_originalPauseDevGuiCallback = nullptr;
bool g_pauseDevGuiCallbackHooked = false;

extern "C" std::uint64_t __fastcall HookPauseDevGuiCallback(void* a, void* b, void* c, void* d) {
    const std::uint64_t result = g_originalPauseDevGuiCallback(a, b, c, d);
    unsigned char* cvar = FindDevGuiCvar();
    if (cvar != nullptr) {
        SetDevGuiCvar(cvar, 2);
        PlayToggleCue(ToggleCue::On);
        Log("Pause menu: Dev GUI chosen; opened DevGUI (devgui 2).");
    } else {
        Log("Pause menu: Dev GUI chosen, but the devgui cvar was not found.");
    }
    return result;
}

bool InstallPauseDevGuiCallbackHook() {
    if (g_layout != &kSteamLayout) {
        return false;
    }
    auto* entry = reinterpret_cast<unsigned char*>(g_executableBase +
                                                   kSteamPauseDevGuiCallbackEntryRva);
    if (memcmp(entry, kSteamPauseDevGuiCallbackEntryBytes,
               sizeof(kSteamPauseDevGuiCallbackEntryBytes)) != 0) {
        return false;
    }
    auto* trampoline = AllocateHookTrampoline();
    if (trampoline == nullptr) {
        return false;
    }
    std::int32_t relative = 0;
    memcpy(&relative, entry + 14, sizeof(relative));
    const std::uintptr_t callTarget = reinterpret_cast<std::uintptr_t>(entry) + 18 + relative;
    unsigned char* cursor = trampoline;
    memcpy(cursor, entry, 13);
    cursor += 13;
    // call qword ptr [rip+2]; jmp +8; dq target
    const unsigned char callAbsolute[] = {0xFF, 0x15, 0x02, 0x00, 0x00, 0x00, 0xEB, 0x08};
    memcpy(cursor, callAbsolute, sizeof(callAbsolute));
    cursor += sizeof(callAbsolute);
    memcpy(cursor, &callTarget, sizeof(callTarget));
    cursor += sizeof(callTarget);
    WriteAbsoluteIndirectJump(cursor, entry + 18);
    FlushInstructionCache(GetCurrentProcess(), trampoline, 0x40);
    unsigned char patch[18];
    memset(patch, 0x90, sizeof(patch));
    WriteAbsoluteIndirectJump(patch, reinterpret_cast<const void*>(&HookPauseDevGuiCallback));
    DWORD oldProtection = 0;
    if (!VirtualProtect(entry, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProtection)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    g_originalPauseDevGuiCallback = reinterpret_cast<PauseCallbackFn>(trampoline);
    RegisterTrampolineUnwind(trampoline, entry, "pause DevGUI");
    memcpy(entry, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(patch), oldProtection, &ignored);
    g_pauseDevGuiCallbackHooked = true;
    Log("Installed the pause-menu DevGUI callback hook at RVA 0x78F140.");
    return true;
}

// DevGUI's own key handler (0x899050) closes it with SetInteger(devgui, 0)
// (0x1028E0 -> 0x102400), which the retail cvar system does not apply, the
// same way it ignores the pause menu's "devgui 1". When that setter is called
// on the devgui cvar, the value is written directly after it returns.
constexpr std::uintptr_t kSteamCvarSetIntegerRva = 0x1028E0;
constexpr unsigned char kSteamCvarSetIntegerBytes[15] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF,
};
using CvarSetIntegerFn = void(__fastcall*)(void*, int, bool);
CvarSetIntegerFn g_originalCvarSetInteger = nullptr;

extern "C" void __fastcall HookCvarSetInteger(void* cvar, int value, bool force) {
    g_originalCvarSetInteger(cvar, value, force);
    if (cvar == reinterpret_cast<void*>(g_executableBase + kSteamDevGuiCvarRva)) {
        unsigned char* devgui = FindDevGuiCvar();
        if (devgui != nullptr) {
            LONG current = 0;
            memcpy(&current, devgui + kCVarIntegerOffset, sizeof(current));
            if (current != value) {
                SetDevGuiCvar(devgui, value);
                if (value == 0) {
                    PlayToggleCue(ToggleCue::Off);
                }
                Log("DevGUI set devgui to %d itself; applied it directly.", value);
            }
        }
    }
}

bool InstallDevGuiCvarSetHook() {
    void* original = nullptr;
    if (g_layout != &kSteamLayout ||
        !InstallInlineHook(kSteamCvarSetIntegerRva, kSteamCvarSetIntegerBytes,
                           sizeof(kSteamCvarSetIntegerBytes),
                           reinterpret_cast<const void*>(&HookCvarSetInteger), &original,
                           "cvar SetInteger (devgui)")) {
        return false;
    }
    g_originalCvarSetInteger = reinterpret_cast<CvarSetIntegerFn>(original);
    return true;
}

// Engine cvars for the FPSFix DevGUI page (debug/devgui_fpsfix): fpsfix_*
// settings are real idCVars, so DevGUI rows (m_linkedCVar / "toggle ...") and
// the console can read and change them. They are built with the engine's own
// constructor (0x100840: this, name, default, flags, description, min, max,
// completion). Normally they are made before the engine registers its static
// cvars: DllMain replaces idCVarSystemLocal::RegisterStatics (vtable +0xD0 of
// the cvar system at 0x31C0640), and the replacement constructs them first on
// the static list (head 0x31C04B0, next at +0x78), so they are registered with
// the engine's own and exist before DevGUI binds its rows' m_linkedCVar. If
// the engine registered its statics before the plugin loaded, they are made on
// the first frame instead, by pointing the static list at just them and calling
// RegisterStatics again (DevGUI rows built before then stay unbound). Each
// frame, a value that
// changed outside the plugin is applied, and the plugin's state is written
// back so DevGUI shows it.
constexpr std::uintptr_t kSteamCvarConstructRva = 0x100840;
constexpr unsigned char kSteamCvarConstructBytes[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x57,
    0x48, 0x83, 0xEC, 0x60, 0x48, 0xC7, 0x40, 0xE8,
};
constexpr std::uintptr_t kSteamCvarStaticListRva = 0x31C04B0;
constexpr std::uintptr_t kSteamCvarStaticsRegisteredRva = 0x31C04B8;
constexpr std::uintptr_t kSteamCvarSystemRva = 0x31C0640;
constexpr std::uintptr_t kSteamCvarSystemVtableRva = 0x1AE6AB8;
constexpr std::size_t kCvarSystemRegisterStaticsSlot = 0xD0;
constexpr std::uintptr_t kSteamCvarRegisterStaticsRva = 0x1020A0;
constexpr std::size_t kCvarNextOffset = 0x78;
constexpr std::size_t kCvarObjectSize = 0x100;
constexpr int kCvarFlagBool = 1;
constexpr int kCvarFlagInteger = 2;
constexpr int kCvarFlagFloat = 4;
using CvarConstructFn = void*(__fastcall*)(void*, const char*, const char*, int, const char*,
                                            float, float, void*);
using CvarRegisterStaticsFn = void(__fastcall*)(void*);
using CvarSetIntegerDirectFn = void(__fastcall*)(void*, int, bool);

enum class FpsFixCvar {
    Camera,
    Transforms,
    Source,
    Skeletons,
    Hands,
    Blood,
    ScreenParticles,
    AbRecord,
    Fps,
    ModelMs,
    PoseMs,
    FlushMs,
    Count,
};

struct FpsFixCvarDefinition {
    const char* name;
    const char* defaultValue;
    int flags;
    const char* description;
    float minimum;
    float maximum;
    bool readOnly;
};

constexpr FpsFixCvarDefinition kFpsFixCvars[] = {
    {"fpsfix_camera", "1", kCvarFlagBool, "FPSFix: high-FPS camera prediction (F10)", 0, 1, false},
    {"fpsfix_transforms", "1", kCvarFlagBool, "FPSFix: world transform interpolation", 0, 1,
     false},
    {"fpsfix_source", "1", kCvarFlagBool,
     "FPSFix: source-level (1) or per-draw (0) transform method", 0, 1, false},
    {"fpsfix_skeletons", "1", kCvarFlagBool, "FPSFix: skeletal interpolation", 0, 1, false},
    {"fpsfix_hands", "1", kCvarFlagBool, "FPSFix: first-person hands correction", 0, 1, false},
    {"fpsfix_blood", "0", kCvarFlagBool, "FPSFix: keep the camera blood effect on (Alt+F10)",
     0, 1, false},
    {"fpsfix_screenParticles", "3", kCvarFlagInteger,
     "FPSFix: screen-particle correction 0 off, 1 matrix, 2 pose, 3 placement", 0, 3, false},
    {"fpsfix_abRecord", "0", kCvarFlagBool, "FPSFix: A/B probe recording (Ctrl+F11)", 0, 1,
     false},
    {"fpsfix_fps", "0", kCvarFlagInteger, "FPSFix: frames per second (read-only)", 0, 100000,
     true},
    {"fpsfix_modelMs", "0", kCvarFlagFloat, "FPSFix: plugin model ms per frame (read-only)", 0,
     1000, true},
    {"fpsfix_poseMs", "0", kCvarFlagFloat, "FPSFix: plugin pose ms per frame (read-only)", 0,
     1000, true},
    {"fpsfix_flushMs", "0", kCvarFlagFloat, "FPSFix: plugin flush ms per frame (read-only)", 0,
     1000, true},
};
static_assert(std::size(kFpsFixCvars) == static_cast<std::size_t>(FpsFixCvar::Count));

std::array<unsigned char*, static_cast<std::size_t>(FpsFixCvar::Count)> g_fpsFixCvars{};
std::array<LONG, static_cast<std::size_t>(FpsFixCvar::Count)> g_fpsFixCvarLast{};
bool g_fpsFixCvarsTried = false;
bool g_fpsFixCvarsReady = false;
std::atomic<bool> g_fpsFixCvarsEarly{false};
CvarRegisterStaticsFn g_originalRegisterStatics = nullptr;
std::uint64_t g_fpsFixStatsCounter = 0;

LONG ReadCvarInteger(const unsigned char* cvar) {
    LONG value = 0;
    memcpy(&value, cvar + kCVarIntegerOffset, sizeof(value));
    return value;
}

void SetFpsFixCvarInteger(unsigned char* cvar, LONG value) {
    reinterpret_cast<CvarSetIntegerDirectFn>(g_executableBase + kSteamCvarSetIntegerRva)(
        cvar, static_cast<int>(value), true);
}

void SetFpsFixCvarFloat(unsigned char* cvar, float value) {
    // Read-only stats: int and float fields are what DevGUI shows.
    *reinterpret_cast<volatile float*>(cvar + kCVarFloatOffset) = value;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(cvar + kCVarIntegerOffset),
                        static_cast<LONG>(value));
}

// Builds the fpsfix_* cvars with the engine constructor, which links each
// onto the static list head.
bool ConstructFpsFixCvars() {
    auto* storage = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, kCvarObjectSize * std::size(kFpsFixCvars),
                     MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (storage == nullptr) {
        return false;
    }
    const auto construct =
        reinterpret_cast<CvarConstructFn>(g_executableBase + kSteamCvarConstructRva);
    for (std::size_t index = 0; index < std::size(kFpsFixCvars); ++index) {
        const FpsFixCvarDefinition& definition = kFpsFixCvars[index];
        unsigned char* cvar = storage + index * kCvarObjectSize;
        construct(cvar, definition.name, definition.defaultValue, definition.flags,
                  definition.description, definition.minimum, definition.maximum, nullptr);
        g_fpsFixCvars[index] = cvar;
    }
    return true;
}

bool FpsFixCvarCodeMatches() {
    return memcmp(reinterpret_cast<const void*>(g_executableBase + kSteamCvarConstructRva),
                  kSteamCvarConstructBytes, sizeof(kSteamCvarConstructBytes)) == 0;
}

void __fastcall HookRegisterStatics(void* cvarSystem) {
    // Only once, and only while the constructor still takes the static-list
    // path (flag byte 0x31C04B8 clear).
    if (!g_fpsFixCvarsEarly.load(std::memory_order_acquire) &&
        *reinterpret_cast<const volatile unsigned char*>(
            g_executableBase + kSteamCvarStaticsRegisteredRva) == 0 &&
        ConstructFpsFixCvars()) {
        g_fpsFixCvarsEarly.store(true, std::memory_order_release);
    }
    g_originalRegisterStatics(cvarSystem);
}

// DllMain: hooks RegisterStatics so the cvars are registered with the engine's.
void InstallEarlyFpsFixCvarHook() {
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    if (base == 0) {
        return;
    }
    g_executableBase = base;
    __try {
        auto** slot = reinterpret_cast<void**>(base + kSteamCvarSystemVtableRva +
                                               kCvarSystemRegisterStaticsSlot);
        if (!FpsFixCvarCodeMatches() ||
            reinterpret_cast<std::uintptr_t>(*slot) != base + kSteamCvarRegisterStaticsRva ||
            *reinterpret_cast<const unsigned char*>(base + kSteamCvarStaticsRegisteredRva) != 0) {
            return;  // Another build, or the statics are already registered.
        }
        DWORD oldProtect = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect)) {
            return;
        }
        g_originalRegisterStatics = reinterpret_cast<CvarRegisterStaticsFn>(*slot);
        *slot = reinterpret_cast<void*>(&HookRegisterStatics);
        VirtualProtect(slot, sizeof(void*), oldProtect, &oldProtect);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// First frame: uses the early cvars, or makes and registers them now.
bool CreateFpsFixCvars() {
    if (g_fpsFixCvarsEarly.load(std::memory_order_acquire)) {
        for (std::size_t index = 0; index < std::size(kFpsFixCvars); ++index) {
            g_fpsFixCvarLast[index] = ReadCvarInteger(g_fpsFixCvars[index]);
        }
        Log("FPSFix cvars: %zu fpsfix_* cvars registered with the engine's statics.",
            std::size(kFpsFixCvars));
        return true;
    }
    if (g_layout != &kSteamLayout || !FpsFixCvarCodeMatches()) {
        return false;
    }
    void* cvarSystem = reinterpret_cast<void*>(g_executableBase + kSteamCvarSystemRva);
    void** systemVtable = *static_cast<void***>(cvarSystem);
    const auto registerStatics = reinterpret_cast<std::uintptr_t>(
        systemVtable[kCvarSystemRegisterStaticsSlot / sizeof(void*)]);
    if (reinterpret_cast<std::uintptr_t>(systemVtable) !=
            g_executableBase + kSteamCvarSystemVtableRva ||
        (registerStatics != g_executableBase + kSteamCvarRegisterStaticsRva &&
         registerStatics != reinterpret_cast<std::uintptr_t>(&HookRegisterStatics))) {
        Log("FPSFix cvars: the cvar system does not match; DevGUI page cvars not created.");
        return false;
    }
    auto** head = reinterpret_cast<unsigned char**>(g_executableBase + kSteamCvarStaticListRva);
    unsigned char* const oldHead = *head;
    if (!ConstructFpsFixCvars()) {
        return false;
    }
    // The constructors pushed the new cvars onto the static list head; register
    // only them, then reconnect the list.
    unsigned char* const firstCreated = g_fpsFixCvars[0];
    unsigned char* savedNext = nullptr;
    memcpy(&savedNext, firstCreated + kCvarNextOffset, sizeof(savedNext));
    if (savedNext != oldHead || *head != g_fpsFixCvars[std::size(kFpsFixCvars) - 1]) {
        Log("FPSFix cvars: unexpected static-list layout; not registered.");
        return false;
    }
    unsigned char* const terminator = nullptr;
    memcpy(firstCreated + kCvarNextOffset, &terminator, sizeof(terminator));
    reinterpret_cast<CvarRegisterStaticsFn>(g_executableBase + kSteamCvarRegisterStaticsRva)(
        cvarSystem);
    memcpy(firstCreated + kCvarNextOffset, &savedNext, sizeof(savedNext));
    for (std::size_t index = 0; index < std::size(kFpsFixCvars); ++index) {
        g_fpsFixCvarLast[index] = ReadCvarInteger(g_fpsFixCvars[index]);
    }
    Log("FPSFix cvars: registered %zu fpsfix_* cvars late (the engine's statics were "
        "registered before the plugin loaded); DevGUI rows built earlier stay unbound.",
        std::size(kFpsFixCvars));
    return true;
}

LONG FpsFixRuntimeValue(FpsFixCvar which) {
    switch (which) {
        case FpsFixCvar::Camera: return g_enabled.load(std::memory_order_relaxed) ? 1 : 0;
        case FpsFixCvar::Transforms:
            return g_transformInterpolationRuntimeEnabled.load(std::memory_order_relaxed) ? 1 : 0;
        case FpsFixCvar::Source: return SourceLevelWritesSelected() ? 1 : 0;
        case FpsFixCvar::Skeletons:
            return g_skeletalInterpolationRuntimeEnabled.load(std::memory_order_relaxed) ? 1 : 0;
        case FpsFixCvar::Hands:
            return g_firstPersonHandsRuntimeEnabled.load(std::memory_order_relaxed) ? 1 : 0;
        case FpsFixCvar::Blood: return g_forceBloodEffect.load(std::memory_order_relaxed) ? 1 : 0;
        case FpsFixCvar::ScreenParticles: return g_screenParticleMode.load(std::memory_order_relaxed);
        case FpsFixCvar::AbRecord: return g_interpolationAbProbe.capturing ? 1 : 0;
        default: return 0;
    }
}

// A value changed from DevGUI or the console: apply it like the hotkey would.
void ApplyFpsFixCvar(FpsFixCvar which, LONG value) {
    const bool on = value != 0;
    switch (which) {
        case FpsFixCvar::Camera:
            g_enabled.store(on, std::memory_order_relaxed);
            g_prediction.initialized = false;
            break;
        case FpsFixCvar::Transforms:
            g_transformInterpolationRuntimeEnabled.store(on, std::memory_order_relaxed);
            break;
        case FpsFixCvar::Source:
            if (g_sourceLevelInstalled && g_sourceLevelWrites) {
                g_sourceLevelRuntimeEnabled.store(on, std::memory_order_relaxed);
            }
            break;
        case FpsFixCvar::Skeletons:
            g_skeletalInterpolationRuntimeEnabled.store(on, std::memory_order_relaxed);
            break;
        case FpsFixCvar::Hands:
            g_firstPersonHandsRuntimeEnabled.store(on, std::memory_order_relaxed);
            break;
        case FpsFixCvar::Blood:
            g_forceBloodEffect.store(on, std::memory_order_relaxed);
            break;
        case FpsFixCvar::ScreenParticles:
            if (g_screenParticleHookInstalled) {
                g_screenParticleMode.store(std::max<LONG>(0, std::min<LONG>(3, value)),
                                           std::memory_order_relaxed);
            }
            break;
        case FpsFixCvar::AbRecord:
            if (g_enableInterpolationAbProbe && on != g_interpolationAbProbe.capturing) {
                if (on) {
                    StartInterpolationAbSegment();
                } else {
                    StopInterpolationAbSegment("fpsfix_abRecord");
                }
            }
            break;
        default:
            return;
    }
    PlayToggleCue(on ? ToggleCue::On : ToggleCue::Off);
    Log("DevGUI/console: %s %ld.", kFpsFixCvars[static_cast<std::size_t>(which)].name,
        static_cast<long>(value));
}

// Game thread, once per frame.
void SyncFpsFixCvars() {
    if (!g_overlay) {
        return;
    }
    if (!g_fpsFixCvarsTried) {
        g_fpsFixCvarsTried = true;
        g_fpsFixCvarsReady = CreateFpsFixCvars();
    }
    if (!g_fpsFixCvarsReady) {
        return;
    }
    for (std::size_t index = 0; index < std::size(kFpsFixCvars); ++index) {
        if (kFpsFixCvars[index].readOnly) {
            continue;
        }
        const auto which = static_cast<FpsFixCvar>(index);
        unsigned char* cvar = g_fpsFixCvars[index];
        const LONG current = ReadCvarInteger(cvar);
        if (current != g_fpsFixCvarLast[index]) {
            ApplyFpsFixCvar(which, current);
        }
        const LONG runtime = FpsFixRuntimeValue(which);
        if (runtime != current) {
            SetFpsFixCvarInteger(cvar, runtime);
        }
        g_fpsFixCvarLast[index] = ReadCvarInteger(cvar);
    }
    const std::uint64_t now = ReadPerformanceCounter();
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    if (now - g_fpsFixStatsCounter >= static_cast<std::uint64_t>(frequency.QuadPart / 2)) {
        g_fpsFixStatsCounter = now;
        UpdateOverlayStatistics();
        const OverlayStatistics& stats = g_overlayStatistics;
        SetFpsFixCvarFloat(g_fpsFixCvars[static_cast<std::size_t>(FpsFixCvar::Fps)],
                           static_cast<float>(stats.fps));
        SetFpsFixCvarFloat(g_fpsFixCvars[static_cast<std::size_t>(FpsFixCvar::ModelMs)],
                           static_cast<float>(stats.modelMs));
        SetFpsFixCvarFloat(g_fpsFixCvars[static_cast<std::size_t>(FpsFixCvar::PoseMs)],
                           static_cast<float>(stats.poseMs));
        SetFpsFixCvarFloat(g_fpsFixCvars[static_cast<std::size_t>(FpsFixCvar::FlushMs)],
                           static_cast<float>(stats.flushMs));
    }
}

bool InstallDevGuiTextLogHook() {
    if (g_layout != &kSteamLayout) {
        return false;
    }
    void* original = nullptr;
    if (!InstallInlineHook(kSteamDevGuiTextRva, kSteamDevGuiTextBytes,
                           kSteamDevGuiTextHookLength,
                           reinterpret_cast<const void*>(&HookDevGuiText), &original,
                           "DevGUI text")) {
        return false;
    }
    g_originalDevGuiText = reinterpret_cast<DevGuiTextFn>(original);
    if (InstallInlineHook(kSteamDevGuiPassRva, kSteamDevGuiPassBytes,
                          kSteamDevGuiPassHookLength,
                          reinterpret_cast<const void*>(&HookDevGuiPass), &original,
                          "DevGUI pass")) {
        g_originalDevGuiPass = reinterpret_cast<DevGuiPassFn>(original);
        Log("DevGUI: Ctrl+F10 opens/closes it; it is drawn by the D3D11 overlay.");
        InstallPauseMenuHook();
    }
    return true;
}


// Diagnostics/CrashLog: a first-chance vectored handler that logs fatal-looking
// exceptions (access violations and similar) with the faulting module offset,
// the argument registers, and return addresses found on the stack. It never
// handles the exception; the game's own handling continues unchanged.
std::atomic<int> g_crashLogCount{0};

void DescribeCodeAddress(std::uintptr_t address, char* output, std::size_t capacity) {
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(address), &module) &&
        module != nullptr) {
        char path[MAX_PATH]{};
        GetModuleFileNameA(module, path, MAX_PATH);
        const char* name = strrchr(path, '\\');
        name = name != nullptr ? name + 1 : path;
        sprintf_s(output, capacity, "%s+0x%llX", name,
                  static_cast<unsigned long long>(
                      address - reinterpret_cast<std::uintptr_t>(module)));
        return;
    }
    sprintf_s(output, capacity, "0x%llX", static_cast<unsigned long long>(address));
}

bool IsInLoadedImage(std::uintptr_t address) {
    HMODULE module = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(address), &module) &&
           (module == reinterpret_cast<HMODULE>(g_executableBase) ||
            module == g_pluginModule);
}

// Raw fault addresses: says what the memory is (free, a released or still
// committed private allocation, an image) so a freed hook trampoline can be told
// apart from a jump into garbage.
void LogRawAddressRegion(const char* label, std::uintptr_t address) {
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) == 0) {
        Log("CrashLog:   %s 0x%llX: VirtualQuery failed (%lu).", label,
            static_cast<unsigned long long>(address), GetLastError());
        return;
    }
    const char* state = region.State == MEM_COMMIT    ? "commit"
                        : region.State == MEM_RESERVE ? "reserve"
                        : region.State == MEM_FREE    ? "free"
                                                      : "?";
    const char* type = region.Type == MEM_IMAGE     ? "image"
                       : region.Type == MEM_MAPPED  ? "mapped"
                       : region.Type == MEM_PRIVATE ? "private"
                                                    : "none";
    Log("CrashLog:   %s 0x%llX: AllocationBase=0x%llX BaseAddress=0x%llX RegionSize=0x%llX "
        "State=%s Protect=0x%lX AllocationProtect=0x%lX Type=%s",
        label, static_cast<unsigned long long>(address),
        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(region.AllocationBase)),
        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(region.BaseAddress)),
        static_cast<unsigned long long>(region.RegionSize), state, region.Protect,
        region.AllocationProtect, type);
}

void LogLoadedModules() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE) {
        Log("CrashLog: module list unavailable (%lu).", GetLastError());
        return;
    }
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Module32FirstW(snapshot, &entry); more;
         more = Module32NextW(snapshot, &entry)) {
        const auto base = reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
        Log("CrashLog:   module 0x%llX-0x%llX %ls",
            static_cast<unsigned long long>(base),
            static_cast<unsigned long long>(base + entry.modBaseSize), entry.szExePath);
    }
    CloseHandle(snapshot);
}

// ntdll keeps the last unloaded DLLs (name, base, size); a jump into one of
// those ranges names the DLL that owned freed code.
struct RtlUnloadEvent {
    std::uintptr_t baseAddress;
    std::size_t sizeOfImage;
    ULONG sequence;
    ULONG timeDateStamp;
    ULONG checkSum;
    WCHAR imageName[32];
    ULONG version[2];
};

void LogUnloadedModules(std::uintptr_t faultAddress) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    using GetTraceEx = void(NTAPI*)(ULONG**, ULONG**, void**);
    auto getTrace = ntdll != nullptr ? reinterpret_cast<GetTraceEx>(
                                           GetProcAddress(ntdll, "RtlGetUnloadEventTraceEx"))
                                     : nullptr;
    if (getTrace == nullptr) {
        return;
    }
    ULONG* elementSize = nullptr;
    ULONG* elementCount = nullptr;
    void* events = nullptr;
    getTrace(&elementSize, &elementCount, &events);
    if (elementSize == nullptr || elementCount == nullptr || events == nullptr ||
        *elementSize < sizeof(RtlUnloadEvent)) {
        return;
    }
    const auto* bytes = static_cast<const std::uint8_t*>(events);
    for (ULONG index = 0; index < *elementCount; ++index) {
        const auto* event =
            reinterpret_cast<const RtlUnloadEvent*>(bytes + index * *elementSize);
        if (event->baseAddress == 0) {
            continue;
        }
        const bool owns = faultAddress >= event->baseAddress &&
                          faultAddress < event->baseAddress + event->sizeOfImage;
        Log("CrashLog:   unloaded 0x%llX-0x%llX %.32ls%s",
            static_cast<unsigned long long>(event->baseAddress),
            static_cast<unsigned long long>(event->baseAddress + event->sizeOfImage),
            event->imageName, owns ? "  <-- contains the fault address" : "");
    }
}

// Dump folder: the WER LocalDumps DumpFolder when one is set (WER itself may
// never run if another in-process handler ends the game), else a crashdumps
// folder next to the plugin.
void CrashDumpFolder(wchar_t* output, DWORD capacity) {
    output[0] = L'\0';
    // The per-executable key (LocalDumps\<exe name>) wins over the global one,
    // as it does for WER.
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    const wchar_t* exeName = wcsrchr(exePath, L'\\');
    exeName = exeName != nullptr ? exeName + 1 : exePath;
    wchar_t keys[2][MAX_PATH]{};
    swprintf_s(keys[0],
               L"SOFTWARE\\Microsoft\\Windows\\Windows Error Reporting\\LocalDumps\\%ls",
               exeName);
    wcscpy_s(keys[1], L"SOFTWARE\\Microsoft\\Windows\\Windows Error Reporting\\LocalDumps");
    for (const auto& key : keys) {
        wchar_t raw[MAX_PATH]{};
        DWORD bytes = sizeof(raw);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"DumpFolder",
                         RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, raw,
                         &bytes) == ERROR_SUCCESS &&
            raw[0] != L'\0' &&
            ExpandEnvironmentStringsW(raw, output, capacity) > 0 && output[0] != L'\0') {
            CreateDirectoryW(output, nullptr);
            return;
        }
    }
    BuildSiblingPath(output, capacity, L"crashdumps");
    CreateDirectoryW(output, nullptr);
}

std::atomic<bool> g_crashDumpWritten{false};

void WriteCrashDump(EXCEPTION_POINTERS* info) {
    if (g_crashDumpWritten.exchange(true)) {
        return;
    }
    HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
    using WriteDump = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                    PMINIDUMP_EXCEPTION_INFORMATION,
                                    PMINIDUMP_USER_STREAM_INFORMATION,
                                    PMINIDUMP_CALLBACK_INFORMATION);
    auto writeDump = dbghelp != nullptr ? reinterpret_cast<WriteDump>(
                                              GetProcAddress(dbghelp, "MiniDumpWriteDump"))
                                        : nullptr;
    if (writeDump == nullptr) {
        Log("CrashLog: dbghelp MiniDumpWriteDump unavailable; no dump written.");
        return;
    }
    wchar_t folder[MAX_PATH]{};
    CrashDumpFolder(folder, MAX_PATH);
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t path[MAX_PATH]{};
    swprintf_s(path, L"%ls\\d2_%lu_%04u%02u%02u_%02u%02u%02u.dmp", folder,
               GetCurrentProcessId(), time.wYear, time.wMonth, time.wDay, time.wHour,
               time.wMinute, time.wSecond);
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        Log("CrashLog: could not create %ls (%lu).", path, GetLastError());
        return;
    }
    MINIDUMP_EXCEPTION_INFORMATION exception{};
    exception.ThreadId = GetCurrentThreadId();
    exception.ExceptionPointers = info;
    exception.ClientPointers = FALSE;
    const auto type = static_cast<MINIDUMP_TYPE>(
        MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithDataSegs |
        MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
        MiniDumpWithHandleData);
    const BOOL ok = writeDump(GetCurrentProcess(), GetCurrentProcessId(), file, type,
                              &exception, nullptr, nullptr);
    const DWORD error = ok ? 0 : GetLastError();
    CloseHandle(file);
    if (ok) {
        Log("CrashLog: wrote %ls", path);
    } else {
        Log("CrashLog: MiniDumpWriteDump failed (0x%lX).", error);
    }
}

LONG CALLBACK CrashLogHandler(EXCEPTION_POINTERS* info) {
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_IN_PAGE_ERROR &&
        code != 0xC0000409 && code != 0xE06D7363 && code != 0x80000003 &&
        code != 0xC0000374 && code != 0xC000041D) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // C++ throws (0xE06D7363) are normal and caught at startup; they get their
    // own small budget so a later fatal exception is always logged.
    static std::atomic<int> cppThrows{0};
    if (code == 0xE06D7363) {
        if (cppThrows.fetch_add(1, std::memory_order_relaxed) >= 12) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
    } else if (g_crashLogCount.fetch_add(1, std::memory_order_relaxed) >= 12) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const CONTEXT& context = *info->ContextRecord;
    char where[MAX_PATH + 32]{};
    DescribeCodeAddress(reinterpret_cast<std::uintptr_t>(
                            info->ExceptionRecord->ExceptionAddress), where, sizeof(where));
    char access[96]{};
    if (code == EXCEPTION_ACCESS_VIOLATION &&
        info->ExceptionRecord->NumberParameters >= 2) {
        const ULONG_PTR kind = info->ExceptionRecord->ExceptionInformation[0];
        sprintf_s(access, " (%s 0x%llX)",
                  kind == 0 ? "read" : kind == 1 ? "write" : kind == 8 ? "execute" : "?",
                  static_cast<unsigned long long>(
                      info->ExceptionRecord->ExceptionInformation[1]));
    }
    Log("CrashLog: exception 0x%08lX at %s%s on thread %lu.", code, where, access,
        GetCurrentThreadId());
    Log("CrashLog:   rax=%llX rbx=%llX rcx=%llX rdx=%llX rsi=%llX rdi=%llX",
        context.Rax, context.Rbx, context.Rcx, context.Rdx, context.Rsi, context.Rdi);
    Log("CrashLog:   r8=%llX r9=%llX r10=%llX r11=%llX rsp=%llX rbp=%llX",
        context.R8, context.R9, context.R10, context.R11, context.Rsp, context.Rbp);
    const auto faultAddress =
        reinterpret_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionAddress);
    HMODULE faultModule = nullptr;
    const bool rawFault = !GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(faultAddress), &faultModule);
    const bool executeFault = code == EXCEPTION_ACCESS_VIOLATION &&
                              info->ExceptionRecord->NumberParameters >= 2 &&
                              info->ExceptionRecord->ExceptionInformation[0] == 8;
    if (rawFault) {
        LogRawAddressRegion("fault", faultAddress);
    }
    if (code == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2) {
        const auto target =
            static_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
        if (target != faultAddress && target >= 0x10000) {
            LogRawAddressRegion("target", target);
        }
    }
    // A jump into unowned memory is never recovered from; describe the process
    // once and write a dump before any other handler can end it.
    if (code == EXCEPTION_ACCESS_VIOLATION && (executeFault || rawFault)) {
        static std::atomic<bool> described{false};
        if (!described.exchange(true)) {
            LogLoadedModules();
            LogUnloadedModules(faultAddress);
        }
        WriteCrashDump(info);
    }
    if (code == EXCEPTION_STACK_OVERFLOW) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto* stack = reinterpret_cast<const std::uintptr_t*>(context.Rsp);
    int found = 0;
    for (int slot = 0; slot < 256 && found < 16; ++slot) {
        if (!IsReadableMemory(stack + slot, sizeof(std::uintptr_t))) {
            break;
        }
        const std::uintptr_t value = stack[slot];
        if (value < 0x10000 || !IsInLoadedImage(value)) {
            continue;
        }
        char frame[MAX_PATH + 32]{};
        DescribeCodeAddress(value, frame, sizeof(frame));
        Log("CrashLog:   stack[+0x%X] %s", slot * 8, frame);
        ++found;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

DWORD WINAPI InstallThread(void*) {
    g_executableBase = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    if (!ValidateWorldTransformInterpolationMath()) {
        Log("World-transform interpolation self-test failed; hooks were not installed.");
        return 0;
    }
    if (g_executableBase == 0) {
        return 0;
    }
    RollLogIfLarge();
    LoadConfiguration();
    // Before the layout check: the game creates its swap chain during startup.
    if (g_presentMode == 2 || g_presentMode == 3) {
        InstallFlipSwapChainHooks();
    }
    if (g_crashLog) {
        g_crashLogHandle = AddVectoredExceptionHandler(1, CrashLogHandler);
        if (g_crashLogHandle != nullptr) {
            Log("CrashLog: first-chance exception logging is on.");
        }
    }
    if (!VerifyExecutableLayout()) {
        return 0;
    }
    if (g_enableTelemetry) {
        InitializeTelemetry();
    }
    if (InstallHook()) {
        InstallMouseLookDeltaPatch();
        InstallSourceLevelHooks();
        if (g_sourceLevelInstalled) {
            InstallScreenParticleHook();
        }
        InstallCameraCutLogHooks();
        // In source mode both the world and first-person layers run after the
        // flush; the per-draw hook is kept only for the A/B comparison.
        const bool perDrawNeeded =
            !(g_sourceLevelInstalled && g_sourceLevelWrites &&
              (g_sourceLevelHands || !g_stabilizeFirstPersonHands)) ||
            g_enableInterpolationAbProbe;
        if (perDrawNeeded) {
            InstallRenderModelGpuCopyHook();
        } else {
            g_renderModelGpuCopyHookSkipped = true;
            Log("Renderer model GPU-copy hook not installed: source-level world and "
                "first-person transforms run after the render-world flush.");
        }
        InstallSkinnedPoseUploadHook();
        InstallShadowCasterBuildHooks();
        if (g_renderWorldExportEnabled) {
            InstallViewParmSetupHook();
            InstallModelMatricesHook();
            InstallModelSurfaceDrawHook();
            InstallStaticDrawOwnerHooks();
            InstallShadowOwnerHooks();
            InstallPassTaskHooks();
        }
        if (g_overlay) {
            InstallDevGuiTextLogHook();
            InstallPauseDevGuiCallbackHook();
            InstallDevGuiCvarSetHook();
        }
        InstallCameraBloodHooks();
    }
    return 0;
}

}  // namespace

// Render-world snapshot for other mods; see BuildRenderWorldExport. Returns
// null on a version mismatch, when disabled, or before the first snapshot.
extern "C" __declspec(dllexport) const void* D2RW_GetSnapshot(std::uint32_t wantVersion) {
    return GetRenderWorldSnapshot(wantVersion);
}

extern "C" __declspec(dllexport) const void* D2RW_GetStaticWorld(std::uint32_t wantVersion) {
    return GetStaticWorld(wantVersion);
}

// A material's parameter value (16 bytes, e.g. vegetanim/leafamplitude 972)
// from its block at +0x70 (values +0, u16 indices +0x10, count +0x18).
// Returns false when the material does not set it (the shader then uses the
// parameter's default, decl+0x50).
extern "C" __declspec(dllexport) bool D2RW_MaterialParm(const void* materialPointer,
                                                        std::uint32_t index, float* out4) {
    const auto* material = static_cast<const unsigned char*>(materialPointer);
    if (material == nullptr || out4 == nullptr || g_layout != &kSteamLayout) {
        return false;
    }
    const unsigned char* block = material + 0x70;
    const auto* values = ReadAt<const unsigned char*>(block, 0x0);
    const auto* indices = ReadAt<const std::uint16_t*>(block, 0x10);
    const std::uint32_t count = ReadAt<std::uint32_t>(block, 0x18) & 0xFFFFFF;
    for (std::uint32_t k = 0; values != nullptr && indices != nullptr && k < count; ++k) {
        if (indices[k] == index) {
            memcpy(out4, values + static_cast<std::size_t>(k) * 16, 16);
            return true;
        }
    }
    return false;
}

// The main view's time and environment parameters (D2RWViewParms, version 1),
// updated once per frame on the main thread; read it with its seqlock.
extern "C" __declspec(dllexport) const void* D2RW_GetViewParms(std::uint32_t wantVersion) {
    // Version 2 only appends fields, so a version-1 reader gets the same object.
    return (wantVersion == 1 || wantVersion == 2) && g_layout == &kSteamLayout &&
                   g_viewParms.sequence != 0
        ? &g_viewParms : nullptr;
}

namespace {
bool ReadDrawnMatricesUnguarded(const unsigned char* model, float* out) {
    memcpy(out + 0, model + kRenderModelViewMatrixOffset, 64);
    memcpy(out + 16, model + kRenderModelMvpMatrixOffset, 64);
    memcpy(out + 32, model + kRenderModelPreviousViewMatrixOffset, 64);
    memcpy(out + 48, model + kRenderModelPreviousMvpMatrixOffset, 64);
    return true;
}
}  // namespace

// The matrices the cull job (0x31AD30 -> 0x31B7D0, via 0x340410) last wrote
// into a render model, i.e. exactly what the GPU copy 0x319560 hands the
// shader for normal views: out64[0..15] view x model (+0x120), [16..31] MVP
// (+0x1A0), [32..47] previous view x model (+0x160), [48..63] previous MVP
// (+0x1E0), in the same layout as D2RWModel::world. One slot per model: the last view to
// cull it this frame wins, and nothing tags which view that was. Call it on
// the render thread after the cull jobs (e.g. at a draw), with a model
// pointer from the current snapshot. Faulting reads return false.
extern "C" __declspec(dllexport) bool D2RW_ReadDrawnMatrices(const void* model, float* out64) {
    if (model == nullptr || out64 == nullptr || g_layout != &kSteamLayout) {
        return false;
    }
    __try {
        return ReadDrawnMatricesUnguarded(static_cast<const unsigned char*>(model), out64);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Who last wrote those matrices (see HookModelMatrices), all decided at write
// time: out4[0] = 1 when the writer's view was one of the last four main
// viewDefs (main-thread view setups), out4[1] = the newest flush serial when
// it was written, out4[2] = how many views wrote it in that serial (1 = no
// other view overwrote it), out4[3] = the flush serial (low 32 bits of
// D2RWViewParms::flushSerial) of the main view it was built for, valid when
// out4[0] is 1. The renderer runs about a frame behind the main thread, so
// match draws by out4[3], not by the newest D2RWViewParms.
// Returns false when this model was never written by the gather pass.
extern "C" __declspec(dllexport) bool D2RW_ReadDrawnView(const void* model, std::uint32_t* out4) {
    if (model == nullptr || out4 == nullptr || !g_drawnStamps) {
        return false;
    }
    std::uint16_t handle = 0;
    __try {
        memcpy(&handle, static_cast<const unsigned char*>(model) + kRenderModelHandleOffset,
               sizeof(handle));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    const DrawnStamp& stamp = g_drawnStamps[handle];
    const std::uint32_t serial = stamp.serial.load(std::memory_order_acquire);
    if (stamp.model.load(std::memory_order_relaxed) != model) {
        return false;
    }
    out4[0] = stamp.mainView.load(std::memory_order_relaxed);
    out4[1] = serial;
    out4[2] = stamp.writes.load(std::memory_order_relaxed);
    out4[3] = stamp.viewSerial.load(std::memory_order_relaxed);
    return true;
}

// The MV/MVP the draw path 0x319BB0 last built for a model (bit-exact what
// that draw's parameters got): out32[0..15] MV, [16..31] MVP, same layout as
// D2RWModel::world. out4[0] = 1 when built for the main view, out4[1] = flush
// serial (low 32 bits of D2RWViewParms::flushSerial; equal = this frame),
// out4[2] = builds for this model in that serial, out4[3] = reserved (0).
// False if never built.
extern "C" __declspec(dllexport) bool D2RW_ReadDrawMatrices(const void* model, float* out32,
                                                            std::uint32_t* out4) {
    if (model == nullptr || out32 == nullptr || out4 == nullptr || !g_drawMatrices) {
        return false;
    }
    std::uint16_t handle = 0;
    __try {
        memcpy(&handle, static_cast<const unsigned char*>(model) + kRenderModelHandleOffset,
               sizeof(handle));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    DrawMatrices& entry = g_drawMatrices[handle];
    LockDrawMatrices(entry);
    const bool found = entry.model == model;
    if (found) {
        memcpy(out32, entry.mv, sizeof(entry.mv));
        memcpy(out32 + 16, entry.mvp, sizeof(entry.mvp));
        out4[0] = entry.view == g_mainViewDef.load(std::memory_order_relaxed) ? 1u : 0u;
        out4[1] = entry.serial;
        out4[2] = entry.writes;
        out4[3] = 0;
    }
    entry.lock.store(0, std::memory_order_release);
    return found;
}

// Call from a D3D11 draw callback (DrawIndexed*, on the context the draw is
// recorded into, same thread): the engine object that owns this draw, or
// false when the plugin has no owner for it (not a model or static-world
// surface draw). The answer is valid only during that call.
extern "C" __declspec(dllexport) bool D2RW_CurrentDrawOwner(D2RWDrawOwner* out) {
    if (out == nullptr || !t_drawOwnerSet) {
        return false;
    }
    memcpy(out, &t_drawOwner, kD2RWDrawOwnerV1Size);  // version-1 layout (48 bytes)
    out->version = 1;
    return true;
}

// The same with the version-2 fields (instanceIds); copies min(size, 64).
extern "C" __declspec(dllexport) bool D2RW_CurrentDrawOwnerEx(void* out, std::uint32_t size) {
    if (out == nullptr || size < kD2RWDrawOwnerV1Size || !t_drawOwnerSet) {
        return false;
    }
    memcpy(out, &t_drawOwner, std::min<std::size_t>(size, sizeof(D2RWDrawOwner)));
    return true;
}

// The render pass the calling thread is recording (D2RWPass, version 1);
// copies min(size, 32). False outside a hooked pass task.
extern "C" __declspec(dllexport) bool D2RW_CurrentPass(void* out, std::uint32_t size) {
    if (out == nullptr || size < 8 || !t_passSet) {
        return false;
    }
    memcpy(out, &t_pass, std::min<std::size_t>(size, sizeof(D2RWPass)));
    return true;
}

// This frame's build-time skin palette for a skinned model (evaluated at
// the flush for every skinned model, never touched by the upload hook):
// copies min(maxJoints, padded) idJointMat rows (12 floats each) and returns
// true only if the complete set for `frameIndex` (D2RWSnapshot::frameIndex)
// is current and holds this model. source: 1 interpolated, 2 CPU pose.
extern "C" __declspec(dllexport) bool D2RW_ReadSkinPalette(const void* model, std::uint32_t frameIndex,
                                                          float* outRows, std::uint32_t maxJoints,
                                                          std::uint32_t* paddedJointCount,
                                                          std::uint8_t* source) {
    if (model == nullptr) {
        return false;
    }
    AcquireSRWLockShared(&g_buildPaletteLock);
    bool ok = false;
    if (g_buildPaletteFrame == frameIndex) {
        std::uint16_t handle = 0;
        memcpy(&handle, static_cast<const unsigned char*>(model) + kRenderModelHandleOffset,
               sizeof(handle));
        if (handle < g_rwPaletteSlots.size()) {
            const RwPaletteSlot& slot = g_rwPaletteSlots[handle];
            if (slot.state != 0 && slot.model == model && slot.buildFrame == frameIndex &&
                slot.buildRows.size() == slot.padded) {
                if (outRows != nullptr) {
                    const std::uint32_t count = std::min(maxJoints, slot.padded);
                    memcpy(outRows, slot.buildRows.data(), count * sizeof(d2_pose::JointMatrix));
                }
                if (paddedJointCount != nullptr) {
                    *paddedJointCount = slot.padded;
                }
                if (source != nullptr) {
                    *source = slot.buildSource;
                }
                ok = true;
            }
        }
    }
    ReleaseSRWLockShared(&g_buildPaletteLock);
    return ok;
}

// A global parameter index (D2RWViewParms::envIndex, material blocks) -> its
// name, e.g. "env/atm/fog/windspeed"; null if unknown.
extern "C" __declspec(dllexport) const char* D2RW_ParmName(std::uint32_t index) {
    return g_layout == &kSteamLayout ? ParmName(index) : nullptr;
}

// idMaterial* (from D2RWSurface or D2RWStaticDraw) -> its decl name, e.g. for
// keying materials. Valid while the material is loaded.
extern "C" __declspec(dllexport) const char* D2RW_MaterialName(const void* material) {
    return ReadMaterialName(static_cast<const unsigned char*>(material));
}


// Albedo texture and alpha test of an idMaterial, as the game binds them
// (Steam 1.77.9.0). The parameter block at material+0x70 holds parallel
// arrays: +0x00 16-byte values, +0x10 u16 global parameter indices, +0x18
// count. The diffuseMap decl comes from [exe+0x229CB68]; its global index is
// decl+0x48 and its default value decl+0x50 (idParmBlock::GetImage 0x342740).
// A texture value starts with an arkImageView*: +0 idImage*, +0x30 the
// game's SRV (created lazily at first bind, 0x2BD380, so it can be null);
// idImage+0x130 is the ID3D11Resource. Per-effect blocks (material+0x90) are
// not followed. Returns false when the material or decl is unavailable.


extern "C" __declspec(dllexport) bool D2RW_MaterialTextures(const void* materialPointer,
                                                            D2RWMaterialTextures* out) {
    if (out == nullptr) {
        return false;
    }
    *out = {};
    out->version = 2;
    out->alphaRef = 0.5f;
    const auto* material = static_cast<const unsigned char*>(materialPointer);
    if (material == nullptr || g_layout != &kSteamLayout || g_executableBase == 0) {
        return false;
    }
    if ((material[0x4B] & 0x10) != 0) {
        out->flags |= 1;
    }
    const auto* decl = ReadAt<const unsigned char*>(
        reinterpret_cast<const unsigned char*>(g_executableBase), 0x229CB68);
    if (decl == nullptr) {
        return false;
    }
    const std::uint32_t type = ReadAt<std::uint32_t>(decl, 0x4C) & 0xF;
    if (type != 1 && type != 2) {
        return false;
    }
    const std::uint32_t index = ReadAt<std::uint32_t>(decl, 0x48);
    const unsigned char* value = decl + 0x50;
    bool found = false;
    const unsigned char* block = material + 0x70;
    const auto* values = ReadAt<const unsigned char*>(block, 0x00);
    const auto* indices = ReadAt<const std::uint16_t*>(block, 0x10);
    const std::uint32_t count = ReadAt<std::uint32_t>(block, 0x18) & 0xFFFFFF;
    for (std::uint32_t k = 0; values != nullptr && indices != nullptr && k < count; ++k) {
        if (indices[k] == index) {
            value = values + static_cast<std::size_t>(k) * 16;
            found = true;
            break;
        }
    }
    if (!found) {
        out->flags |= 2;
    }
    const auto* view = ReadAt<const unsigned char*>(value, 0);
    out->albedoView = const_cast<unsigned char*>(view);
    const auto* image = view != nullptr ? ReadAt<const unsigned char*>(view, 0) : nullptr;
    if (image == nullptr) {
        out->flags |= D2RW_MATERIAL_NO_IMAGE;
        return view != nullptr;
    }
    // The view key is built before the view is created or bound (0x2C2EF0),
    // so the format is valid even while the SRV or the resource is null.
    out->albedoViewFormat = ArkImageViewSrvFormat(view);
    out->albedoSRV = ReadAt<void*>(view, 0x30);
    // Written by image creation (0x2F4060) and the streamer (0x2F4990,
    // 0x2F5530); zeroed by purge (0x2F4910) and reset (0x2E9290).
    out->albedoResource = ReadAt<void*>(image, 0x130);
    if (out->albedoResource == nullptr) {
        out->flags |= D2RW_MATERIAL_NOT_RESIDENT;
    }
    return true;
}

// The DXGI format the game's lazy SRV creation (0x2BD380) uses for an
// arkImageView: the view key at +0x8 carries the DXGI value in bits 13-20
// (written by 0x2C2EF0 when the key is built, so valid before first bind);
// depth (aspect 4/6) and stencil (aspect 5) views are remapped exactly as
// 0x2BD380 does. Bits 0-5 engine format, 10-12 aspect.
std::uint32_t ArkImageViewSrvFormat(const unsigned char* view) {
    const std::uint32_t key = ReadAt<std::uint32_t>(view, 0x8);
    std::uint32_t format = (key >> 13) & 0xFF;
    const std::uint32_t aspect = (key >> 10) & 7;
    const std::uint32_t engineFormat = key & 0x3F;
    if (aspect == 4 || aspect == 6) {
        switch (engineFormat) {
        case 2: format = 56; break;   // R16_UNORM
        case 3: format = 41; break;   // R32_FLOAT
        case 22: format = 46; break;  // R24_UNORM_X8_TYPELESS
        case 23: format = 21; break;  // R32_FLOAT_X8X24_TYPELESS
        default: break;
        }
    } else if (aspect == 5) {
        switch (engineFormat) {
        case 22: format = 47; break;  // X24_TYPELESS_G8_UINT
        case 23: format = 22; break;  // X32_TYPELESS_G8X24_UINT
        default: break;
        }
    }
    return format;
}

// Loads save slot `slot` (load only): the engine's "LoadGame <slot>", as the
// menus issue it, buffered on the main thread at the next render-world flush.
// Works mid-level for a same-map reload or another map. Returns false on a
// build it does not know. Valid slots are the game's; nothing is checked here.
extern "C" __declspec(dllexport) bool D2RW_LoadGame(std::int32_t slot) {
    if (g_layout != &kSteamLayout || slot < 0) {
        return false;
    }
    AcquireSRWLockExclusive(&g_loadRequestLock);
    g_loadRequests.push_back(slot);
    ReleaseSRWLockExclusive(&g_loadRequestLock);
    return true;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_DETACH) {
        g_mailboxShuttingDown.store(true, std::memory_order_release);
        // Threads that outlive this module's teardown (the GPU driver's, at
        // exit) must not reach the crash logger: it would run on destroyed
        // runtime state, and Windows fast-fails the process.
        if (g_crashLogHandle != nullptr) {
            RemoveVectoredExceptionHandler(g_crashLogHandle);
            g_crashLogHandle = nullptr;
        }
    }
    if (reason == DLL_PROCESS_DETACH && g_presentMode == 3) {
        // Not reached on TerminateProcess or a fast-fail, which tells those apart.
        Log("PresentMode=3: process detach (%s).",
            reserved != nullptr ? "the process is exiting normally" : "FreeLibrary");
    }
    if (reason == DLL_PROCESS_ATTACH) {
        g_pluginModule = module;
        DisableThreadLibraryCalls(module);
        InstallEarlyFpsFixCvarHook();
        if (!g_initializationStarted.exchange(true, std::memory_order_acq_rel)) {
            HANDLE thread = CreateThread(nullptr, 0, InstallThread, nullptr, 0, nullptr);
            if (thread != nullptr) {
                CloseHandle(thread);
            }
        }
    }
    return TRUE;
}
