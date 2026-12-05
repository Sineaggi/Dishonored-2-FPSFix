// d2fix_driver.dll: offline contract test for the FPS-fix render-world export API, run by
// d2harness --driver together with the plugin (--asi). Replaces game launches for API changes.
//
//   d2harness --asi <Dishonored2HighFPSFix.asi> --driver d2fix_driver.dll
//             load "loadgame 9" 300 --nosample --then "loadgame 40" 300
//
// Events (harness README): load_finished, frame (1..N per load), then_start (old world still
// alive), then_finished, end (nonzero = failure). Prints "d2fix_driver: PASS|FAIL <check>" lines
// to the run output; `end` returns the number of failures.
//
// Checks
//   after the first load (frame 10): snapshot / static world / static LOD present, extensions 255,
//     loadState 0 and loadGeneration > 0, snapshot worldFreeSerial == D2RW_WorldFreeSerial(),
//     caster bytes present, one visible skinned model's ReadSkinPalette for the snapshot frame.
//   then_start: keeps up to 4 skinned models, their surfaces' materials and the snapshot frame.
//   then_finished: D2RW_WorldFreeSerial() advanced; ReadSkinPalette / ReadDrawMatrices /
//     ReadDrawnView on the kept models return false (and do not fault); MaterialTextures on the
//     kept materials does not fault.
//   after the second load (frame 10): the new snapshot's worldFreeSerial == D2RW_WorldFreeSerial().
//   every frame (ext 7, both loads, same world): buildSerial never goes back; every handle whose
//     caster byte differs from the driver's own copy of the last frame carries changeBuild >
//     the buildSerial the driver last read (what RT relies on to skip unchanged models), and no
//     changeBuild is above the current buildSerial.
//   every frame: wall time between frame events (the export build cost itself is in the plugin
//     log with RenderWorldExportLog=1: "build N ms avg").
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

typedef void (*OutFn)(const char*, ...);
OutFn Out = nullptr;

// Layouts as exported (d2_high_fps_fix.cpp, D2RWSnapshot version 3 with extensions 1..6).
struct D2RWModel {
    void* model;
    std::uint16_t handle;
    std::uint8_t lod;
    std::uint8_t flags;
    std::uint8_t modelClass;
    std::uint8_t visibility;
    std::uint8_t reserved[2];
    std::uint64_t assetId;
    float world[16];
    float prevWorld[16];
    std::uint32_t firstSurface;
    std::uint32_t surfaceCount;
    void* jointBuffer[2];
    const void* jointCpu;
    std::uint32_t jointCount;
    std::uint8_t currentJointBuffer;
    std::uint8_t previousJointBuffer;
    std::uint8_t reserved2[2];
    std::int32_t lodIndex;
    std::int32_t visibleMeshCount;
    const std::int32_t* visibleMeshIndices;
};
static_assert(sizeof(D2RWModel) == 208, "D2RWModel layout");
struct D2RWSurface {
    const void* material;
    // the rest is not used here
};
struct D2RWSnapshot {
    std::uint32_t version;
    std::uint32_t frameIndex;
    std::uint32_t worldGeneration;
    std::uint32_t flags;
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
    const unsigned char* surfaces;  // D2RWSurface records (stride below)
    const void* streams;
    const void* vertexDecls;
    std::uint32_t surfaceCount;
    std::uint32_t streamCount;
    std::uint32_t vertexDeclCount;
    std::uint32_t extensions;
    const void* modelTimes;
    const void* viewParms;
    const void* modelDraw;
    const void* skinPalettes;
    const std::uint8_t* casterBytes;
    std::uint32_t loadGeneration;
    std::uint32_t loadState;
    std::uint64_t worldFreeSerial;
    const std::uint32_t* changeBuild;
    std::uint32_t buildSerial;
    std::uint32_t changedThisBuild;
    std::uint64_t flushFrame;
};
static_assert(offsetof(D2RWSnapshot, sequence) == 68, "sequence");
static_assert(offsetof(D2RWSnapshot, extensions) == 116, "extensions");
static_assert(offsetof(D2RWSnapshot, casterBytes) == 152, "casterBytes");
static_assert(offsetof(D2RWSnapshot, loadGeneration) == 160, "loadGeneration");
static_assert(offsetof(D2RWSnapshot, worldFreeSerial) == 168, "worldFreeSerial");
static_assert(offsetof(D2RWSnapshot, changeBuild) == 176, "changeBuild");
static_assert(offsetof(D2RWSnapshot, buildSerial) == 184, "buildSerial");
static_assert(offsetof(D2RWSnapshot, flushFrame) == 192, "flushFrame");
static_assert(sizeof(D2RWSnapshot) == 200, "D2RWSnapshot size");
constexpr std::size_t kSurfaceStride = 64;  // sizeof(D2RWSurface) in the plugin (cl /d1reportSingleClassLayout)
struct D2RWMaterialTextures {
    std::uint32_t version;
    std::uint32_t flags;
    void* albedoView;
    void* albedoSRV;
    void* albedoResource;
    float alphaRef;
    std::uint32_t albedoViewFormat;
};
constexpr std::uint8_t kRwAlive = 0x01;
constexpr std::uint8_t kRwSkinned = 0x20;

using GetSnapshotFn = const D2RWSnapshot* (*)(std::uint32_t);
using GetFn = const void* (*)(std::uint32_t);
using SerialFn = std::uint64_t (*)();
using ReadSkinPaletteFn = bool (*)(const void*, std::uint32_t, float*, std::uint32_t, std::uint32_t*,
                                  std::uint8_t*);
using ReadDrawMatricesFn = bool (*)(const void*, float*, std::uint32_t*);
using ReadDrawnViewFn = bool (*)(const void*, std::uint32_t*);
using MaterialTexturesFn = bool (*)(const void*, D2RWMaterialTextures*);

GetSnapshotFn GetSnapshot = nullptr;
GetFn GetStaticWorld = nullptr;
GetFn GetStaticLod = nullptr;
SerialFn WorldFreeSerial = nullptr;
SerialFn FrameFlushesDone = nullptr;
ReadSkinPaletteFn ReadSkinPalette = nullptr;
ReadDrawMatricesFn ReadDrawMatrices = nullptr;
ReadDrawnViewFn ReadDrawnView = nullptr;
MaterialTexturesFn MaterialTextures = nullptr;

int g_failures = 0;
int g_phase = 0;  // 0 first load, 1 between then_start and then_finished, 2 after the second load
const void* g_keptModels[4] = {};
const void* g_keptMaterials[4] = {};
int g_keptCount = 0;
int g_keptMaterialCount = 0;
std::uint32_t g_keptFrame = 0;
std::uint64_t g_serialBefore = 0;
LARGE_INTEGER g_frequency{};
LARGE_INTEGER g_lastFrame{};
double g_frameSum[3] = {};
double g_frameMax[3] = {};
int g_frameCount[3] = {};

void Check(bool ok, const char* what) {
    Out("d2fix_driver: %s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        ++g_failures;
    }
}

bool Resolve() {
    if (Out == nullptr) {
        HMODULE d2h = GetModuleHandleA("d2h.dll");
        Out = d2h ? reinterpret_cast<OutFn>(GetProcAddress(d2h, "D2H_Out")) : nullptr;
        QueryPerformanceFrequency(&g_frequency);
    }
    if (GetSnapshot != nullptr) {
        return true;
    }
    HMODULE fix = GetModuleHandleA("Dishonored2HighFPSFix.asi");
    if (fix == nullptr) {
        return false;
    }
    GetSnapshot = reinterpret_cast<GetSnapshotFn>(GetProcAddress(fix, "D2RW_GetSnapshot"));
    GetStaticWorld = reinterpret_cast<GetFn>(GetProcAddress(fix, "D2RW_GetStaticWorld"));
    GetStaticLod = reinterpret_cast<GetFn>(GetProcAddress(fix, "D2RW_GetStaticLod"));
    WorldFreeSerial = reinterpret_cast<SerialFn>(GetProcAddress(fix, "D2RW_WorldFreeSerial"));
    FrameFlushesDone = reinterpret_cast<SerialFn>(GetProcAddress(fix, "D2RW_FrameFlushesDone"));
    ReadSkinPalette = reinterpret_cast<ReadSkinPaletteFn>(GetProcAddress(fix, "D2RW_ReadSkinPalette"));
    ReadDrawMatrices = reinterpret_cast<ReadDrawMatricesFn>(GetProcAddress(fix, "D2RW_ReadDrawMatrices"));
    ReadDrawnView = reinterpret_cast<ReadDrawnViewFn>(GetProcAddress(fix, "D2RW_ReadDrawnView"));
    MaterialTextures = reinterpret_cast<MaterialTexturesFn>(GetProcAddress(fix, "D2RW_MaterialTextures"));
    return GetSnapshot != nullptr;
}

// A consistent copy of the snapshot header (seqlock: even and unchanged around the copy).
bool ReadSnapshot(D2RWSnapshot& copy) {
    const D2RWSnapshot* s = GetSnapshot ? GetSnapshot(3) : nullptr;
    if (s == nullptr) {
        return false;
    }
    for (int attempt = 0; attempt < 64; ++attempt) {
        const std::uint32_t before = s->sequence;
        if (before & 1u) {
            continue;
        }
        MemoryBarrier();
        std::memcpy(&copy, s, sizeof(copy));
        MemoryBarrier();
        if (s->sequence == before) {
            return true;
        }
    }
    return false;
}

void CheckLoadedWorld(const char* label) {
    D2RWSnapshot s{};
    const bool have = ReadSnapshot(s);
    char line[200];
    wsprintfA(line, "%s: snapshot present", label);
    Check(have, line);
    if (!have) {
        return;
    }
    wsprintfA(line, "%s: extensions == 255 (got %u)", label, s.extensions);
    Check(s.extensions == 255, line);
    wsprintfA(line, "%s: loadState 0 in play (got %u), loadGeneration > 0 (got %u)", label, s.loadState,
              s.loadGeneration);
    Check(s.loadState == 0 && s.loadGeneration > 0, line);
    const std::uint64_t live = WorldFreeSerial ? WorldFreeSerial() : ~0ull;
    wsprintfA(line, "%s: snapshot worldFreeSerial %u == D2RW_WorldFreeSerial() %u", label,
              static_cast<unsigned>(s.worldFreeSerial), static_cast<unsigned>(live));
    Check(s.worldFreeSerial == live, line);
    std::uint32_t casters = 0;
    int skinnedIndex = -1;
    for (std::uint32_t i = 0; i < s.modelCount; ++i) {
        const D2RWModel& m = s.models[i];
        if ((m.flags & kRwAlive) == 0) {
            continue;
        }
        casters += s.casterBytes && s.casterBytes[i] != 0;
        if (skinnedIndex < 0 && (m.flags & kRwSkinned) && m.visibleMeshCount > 0 && m.jointCpu) {
            skinnedIndex = static_cast<int>(i);
        }
    }
    wsprintfA(line, "%s: caster bytes present (%u of %u models nonzero)", label, casters, s.modelCount);
    Check(s.casterBytes != nullptr && casters > 0, line);
    if (skinnedIndex >= 0 && ReadSkinPalette) {
        float rows[256 * 12];
        std::uint32_t padded = 0;
        std::uint8_t source = 0;
        const bool ok = ReadSkinPalette(s.models[skinnedIndex].model, s.frameIndex, rows, 256, &padded, &source);
        wsprintfA(line, "%s: ReadSkinPalette on a visible skinned model (frame %u, padded %u, source %u)", label,
                  s.frameIndex, padded, source);
        Check(ok, line);
    } else {
        wsprintfA(line, "%s: a visible skinned model exists", label);
        Check(false, line);
    }
    wsprintfA(line, "%s: static world present", label);
    Check(GetStaticWorld && GetStaticWorld(2) != nullptr, line);
    wsprintfA(line, "%s: static LOD present", label);
    Check(GetStaticLod && GetStaticLod(1) != nullptr, line);
}

void KeepOldWorld() {
    D2RWSnapshot s{};
    g_keptCount = g_keptMaterialCount = 0;
    g_serialBefore = WorldFreeSerial ? WorldFreeSerial() : 0;
    if (!ReadSnapshot(s)) {
        Check(false, "then_start: snapshot present");
        return;
    }
    g_keptFrame = s.frameIndex;
    for (std::uint32_t i = 0; i < s.modelCount && g_keptCount < 4; ++i) {
        const D2RWModel& m = s.models[i];
        if ((m.flags & (kRwAlive | kRwSkinned)) == (kRwAlive | kRwSkinned) && m.model) {
            g_keptModels[g_keptCount++] = m.model;
            if (g_keptMaterialCount < 4 && m.surfaceCount > 0 && s.surfaces) {
                const void* material = nullptr;
                std::memcpy(&material, s.surfaces + kSurfaceStride * m.firstSurface, sizeof(material));
                if (material) {
                    g_keptMaterials[g_keptMaterialCount++] = material;
                }
            }
        }
    }
    Out("d2fix_driver: then_start kept %d skinned models, %d materials, frame %u, world free serial %u\n",
        g_keptCount, g_keptMaterialCount, g_keptFrame, static_cast<unsigned>(g_serialBefore));
}

void CheckAfterFree() {
    char line[200];
    const std::uint64_t now = WorldFreeSerial ? WorldFreeSerial() : 0;
    wsprintfA(line, "then_finished: D2RW_WorldFreeSerial advanced (%u -> %u)", static_cast<unsigned>(g_serialBefore),
              static_cast<unsigned>(now));
    Check(now > g_serialBefore, line);
    // A kept address the allocator gave to a model of the new world is a live
    // model now: calls on it may rightly succeed. Those are counted, not checked.
    D2RWSnapshot now_s{};
    const bool haveNew = ReadSnapshot(now_s);
    int reused = 0, checked = 0;
    int paletteTrue = 0, drawTrue = 0, drawnTrue = 0;
    for (int k = 0; k < g_keptCount; ++k) {
        bool live = false;
        for (std::uint32_t i = 0; haveNew && i < now_s.modelCount && !live; ++i) {
            live = (now_s.models[i].flags & kRwAlive) != 0 && now_s.models[i].model == g_keptModels[k];
        }
        if (live) {
            ++reused;
            continue;
        }
        ++checked;
        float rows[256 * 12];
        std::uint32_t padded = 0, view[4] = {};
        std::uint8_t source = 0;
        float matrices[32];
        paletteTrue += ReadSkinPalette && ReadSkinPalette(g_keptModels[k], g_keptFrame, rows, 256, &padded, &source);
        drawTrue += ReadDrawMatrices && ReadDrawMatrices(g_keptModels[k], matrices, view);
        drawnTrue += ReadDrawnView && ReadDrawnView(g_keptModels[k], view);
    }
    wsprintfA(line, "then_finished: freed-world models refused (palette %d, draw %d, drawn %d true of %d checked; "
                    "%d addresses reused by live new-world models; no fault)",
              paletteTrue, drawTrue, drawnTrue, checked, reused);
    Check(checked > 0 && paletteTrue == 0 && drawTrue == 0 && drawnTrue == 0, line);
    int textures = 0;
    for (int k = 0; k < g_keptMaterialCount; ++k) {
        D2RWMaterialTextures out{};
        out.version = 2;
        textures += MaterialTextures && MaterialTextures(g_keptMaterials[k], &out);
    }
    wsprintfA(line, "then_finished: MaterialTextures on %d kept materials returned (%d true), no fault",
              g_keptMaterialCount, textures);
    Check(true, line);
}

// Extension 7, read the way RT will: compare against the last frame's caster copy.
constexpr std::uint32_t kMaxHandles = 0x10000;
std::uint8_t g_prevCasters[kMaxHandles];
std::uint32_t g_prevCount = 0;
std::uint32_t g_prevSerial = 0;
std::uint32_t g_prevWorldGeneration = ~0u;
std::uint32_t g_ext7Frames = 0, g_ext7Advanced = 0, g_ext7CasterChanges = 0, g_ext7Unstamped = 0;
std::uint32_t g_ext7Future = 0, g_ext7Backwards = 0, g_ext7Stamps = 0;
void CheckChangeStamps() {
    D2RWSnapshot s{};
    if (!ReadSnapshot(s) || (s.extensions & 64u) == 0 || s.changeBuild == nullptr || s.casterBytes == nullptr) {
        g_prevWorldGeneration = ~0u;
        return;
    }
    const std::uint32_t count = s.modelCount < kMaxHandles ? s.modelCount : kMaxHandles;
    if (s.worldGeneration == g_prevWorldGeneration) {
        ++g_ext7Frames;
        if (s.buildSerial < g_prevSerial) {
            ++g_ext7Backwards;
        } else if (s.buildSerial > g_prevSerial) {
            ++g_ext7Advanced;
        }
        const std::uint32_t common = count < g_prevCount ? count : g_prevCount;
        for (std::uint32_t h = 0; h < count; ++h) {
            const std::uint32_t stamp = s.changeBuild[h];
            g_ext7Future += stamp > s.buildSerial;
            g_ext7Stamps += stamp > g_prevSerial;
            if (h < common && s.casterBytes[h] != g_prevCasters[h]) {
                ++g_ext7CasterChanges;
                if (stamp <= g_prevSerial) {
                    if (++g_ext7Unstamped <= 8) {
                        Out("d2fix_driver: unstamped caster change handle %u (%u -> %u), stamp %u, last serial %u\n",
                            h, g_prevCasters[h], s.casterBytes[h], stamp, g_prevSerial);
                    }
                }
            }
        }
    }
    std::memcpy(g_prevCasters, s.casterBytes, count);
    g_prevCount = count;
    g_prevSerial = s.buildSerial;
    g_prevWorldGeneration = s.worldGeneration;
}

// Extension 8: at each frame event the snapshot must be final
// (flushFrame <= FrameFlushesDone()), and a snapshot that was final must never
// be rebuilt under the same flushFrame.
std::uint64_t g_e8LastDone = 0, g_e8LastFlushFrame = 0;
std::uint32_t g_e8LastSequence = 0;
std::uint32_t g_e8Frames = 0, g_e8Advanced = 0, g_e8NotFinal = 0, g_e8RebuiltAfterFinal = 0, g_e8Back = 0;
std::uint32_t g_e8Lag = 0;  // frames where done ran more than one past flushFrame
void CheckFlushesDone() {
    D2RWSnapshot s{};
    if (FrameFlushesDone == nullptr || !ReadSnapshot(s) || (s.extensions & 128u) == 0) {
        return;
    }
    const std::uint64_t done = FrameFlushesDone();
    ++g_e8Frames;
    g_e8Back += done < g_e8LastDone;
    g_e8Advanced += done > g_e8LastDone;
    if (s.flushFrame > done && ++g_e8NotFinal <= 8) {
        Out("d2fix_driver: snapshot not final at frame event: flushFrame %u, done %u\n",
            static_cast<unsigned>(s.flushFrame), static_cast<unsigned>(done));
    }
    g_e8Lag += done > s.flushFrame + 1;
    if (g_e8LastSequence != 0 && s.sequence != g_e8LastSequence && s.flushFrame == g_e8LastFlushFrame &&
        ++g_e8RebuiltAfterFinal <= 8) {
        Out("d2fix_driver: snapshot rebuilt after final: flushFrame %u, sequence %u -> %u\n",
            static_cast<unsigned>(s.flushFrame), g_e8LastSequence, s.sequence);
    }
    g_e8LastDone = done;
    g_e8LastFlushFrame = s.flushFrame;
    g_e8LastSequence = s.sequence;
}

void ReportFlushesDone() {
    char line[240];
    wsprintfA(line, "ext 8 over %u frames: done advanced %u, back %u; not final %u, rebuilt after final %u, "
                    "done more than one past flushFrame %u",
              g_e8Frames, g_e8Advanced, g_e8Back, g_e8NotFinal, g_e8RebuiltAfterFinal, g_e8Lag);
    Check(g_e8Frames > 100 && g_e8Advanced > 100 && g_e8Back == 0 && g_e8NotFinal == 0 && g_e8RebuiltAfterFinal == 0,
          line);
}

void ReportChangeStamps() {
    char line[240];
    wsprintfA(line, "ext 7 over %u frames: serial advanced %u, back %u; %u caster changes, %u unstamped; "
                    "%u stamps read, %u above the serial",
              g_ext7Frames, g_ext7Advanced, g_ext7Backwards, g_ext7CasterChanges, g_ext7Unstamped, g_ext7Stamps,
              g_ext7Future);
    Check(g_ext7Frames > 100 && g_ext7Advanced > 0 && g_ext7Backwards == 0 && g_ext7Unstamped == 0 &&
              g_ext7Future == 0,
          line);
}

void NoteFrame() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (g_lastFrame.QuadPart != 0) {
        const double ms = 1000.0 * static_cast<double>(now.QuadPart - g_lastFrame.QuadPart) /
                          static_cast<double>(g_frequency.QuadPart);
        const int phase = g_phase < 0 ? 0 : (g_phase > 2 ? 2 : g_phase);
        g_frameSum[phase] += ms;
        if (ms > g_frameMax[phase]) {
            g_frameMax[phase] = ms;
        }
        ++g_frameCount[phase];
    }
    g_lastFrame = now;
}

}  // namespace

extern "C" __declspec(dllexport) int D2H_DriverEvent(const char* event, int frame) {
    if (!Resolve()) {
        if (Out) {
            Out("d2fix_driver: FAIL Dishonored2HighFPSFix.asi exports not found at event %s\n", event);
        }
        return lstrcmpA(event, "end") == 0 ? 1 : 0;
    }
    if (lstrcmpA(event, "load_finished") == 0) {
        GetSnapshot(3);      // requests the export
        GetStaticWorld(2);   // and the static world
        g_lastFrame.QuadPart = 0;
        return 0;
    }
    if (lstrcmpA(event, "frame") == 0) {
        NoteFrame();
        if (g_phase != 1) {
            CheckChangeStamps();
            CheckFlushesDone();
        }
        if (frame == 10) {
            CheckLoadedWorld(g_phase == 0 ? "first load" : "second load");
        }
        return 0;
    }
    if (lstrcmpA(event, "then_start") == 0) {
        KeepOldWorld();
        g_prevWorldGeneration = ~0u;
        g_phase = 1;
        return 0;
    }
    if (lstrcmpA(event, "then_finished") == 0) {
        CheckAfterFree();
        g_phase = 2;
        g_lastFrame.QuadPart = 0;
        return 0;
    }
    if (lstrcmpA(event, "end") == 0) {
        ReportChangeStamps();
        ReportFlushesDone();
        const char* names[3] = {"first load", "between", "second load"};
        for (int p = 0; p < 3; ++p) {
            if (g_frameCount[p]) {
                char line[160];
                const int avg100 = static_cast<int>(100.0 * g_frameSum[p] / g_frameCount[p]);
                const int max100 = static_cast<int>(100.0 * g_frameMax[p]);
                wsprintfA(line, "d2fix_driver: frames %s: %d, avg %d.%02d ms, max %d.%02d ms\n", names[p],
                          g_frameCount[p], avg100 / 100, avg100 % 100, max100 / 100, max100 % 100);
                Out("%s", line);
            }
        }
        Out("d2fix_driver: %s (%d failures)\n", g_failures ? "FAIL" : "PASS", g_failures);
        return g_failures;
    }
    return 0;
}
