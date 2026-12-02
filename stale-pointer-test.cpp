// Offline stale-pointer test. Drives the plugin's own MarkDirty, flush,
// particle-placement and camera paths with fake worlds and models, frees or
// reuses the models the way a level change does, and checks that the plugin
// neither touches freed memory nor writes into reused memory. No game files
// are needed.
#include "d2_high_fps_fix.cpp"

namespace {

int g_testFailures = 0;

void Check(bool condition, const char* text) {
    if (!condition) {
        ++g_testFailures;
        std::fprintf(stderr, "FAIL: %s\n", text);
    }
}

// Runs a step; an access violation is a failed check instead of a crash.
bool RunGuarded(void (*step)()) {
    __try {
        step();
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

struct FakeWorld {
    std::vector<unsigned char> bytes = std::vector<unsigned char>(0x20560, 0);
    std::array<void*, 16> models{};

    FakeWorld() {
        void** data = models.data();
        memcpy(bytes.data() + kRenderWorldModelArrayOffset, &data, sizeof(data));
        const auto count = static_cast<std::uint32_t>(models.size());
        memcpy(bytes.data() + kRenderWorldModelCountOffset, &count, sizeof(count));
    }
    void* pointer() { return bytes.data(); }
};

// Every model has its own pages, so freeing one makes any access fault.
unsigned char* NewModel(FakeWorld& world, std::uint16_t handle) {
    auto* model = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, kSkinnedModelSize + 0x1000, MEM_RESERVE | MEM_COMMIT,
                     PAGE_READWRITE));
    const std::uintptr_t vtable = g_executableBase + g_layout->renderModelStaticVtable.rva;
    memcpy(model, &vtable, sizeof(vtable));
    const Matrix4 identity = TransformMatrix(
        Transform{{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f}});
    memcpy(model + kRenderModelMatrixOffset, &identity, sizeof(identity));
    memcpy(model + kRenderModelInverseMatrixOffset, &identity, sizeof(identity));
    const float depthHack = 0.5f;  // first-person: the simplest eligible model
    memcpy(model + kRenderModelDepthHackOffset, &depthHack, sizeof(depthHack));
    void* owner = world.pointer();
    memcpy(model + kRenderModelWorldOffset, &owner, sizeof(owner));
    memcpy(model + kRenderModelHandleOffset, &handle, sizeof(handle));
    world.models[handle] = model;
    return model;
}

void Unregister(FakeWorld& world, std::uint16_t handle) { world.models[handle] = nullptr; }
void* __fastcall StubDestructor(void* object) { return object; }

// The engine's delete: the base destructor runs (hooked), then the memory goes.
void FreeModel(unsigned char* model) {
    HookModelBaseDestructor(model);
    VirtualFree(model, 0, MEM_RELEASE);
}

void __fastcall StubFlush(void*, std::uintptr_t) {}
void __fastcall StubMarkDirty(void*, std::uintptr_t) {}

void Flush(FakeWorld& world) {
    ++g_presentationContext.serial;
    g_presentationContext.valid = true;
    g_presentationContext.simulationTime += 1.0 / 120.0;
    g_presentationContext.scaledTime = g_presentationContext.simulationTime;
    g_presentationSerial.store(g_presentationContext.serial);
    HookRenderWorldFlush(world.pointer(), 0);
}

void MarkDirty(unsigned char* model) {
    HookRenderModelMarkDirty(model, kRenderModelDirtyTransform);
}

// Two commits make a model a track.
void Track(FakeWorld& world, unsigned char* model) {
    MarkDirty(model);
    Flush(world);
    MarkDirty(model);
    Flush(world);
}

void Reset() {
    // Element by element: these tables are too large for a stack temporary.
    for (SourceTrack& track : g_sourceTracks) {
        track = SourceTrack{};
    }
    g_sourceActive.clear();
    g_sourceListed.fill(false);
    g_sourceDirty.clear();
    g_sourcePending.fill(SourcePendingEntry{});
    g_screenPlacements.fill(ScreenParticlePlacement{});
    g_screenParticles.fill(ScreenParticleEntry{});
    g_sourceFlushInProgress.store(false);
    // The previous test's worlds are treated as freed by the engine, which is
    // the only thing that makes a world unknown.
    g_sourceWorlds.fill(nullptr);
    AcquireSRWLockExclusive(&g_freedModelsLock);
    g_freedModels.clear();
    ReleaseSRWLockExclusive(&g_freedModelsLock);
    g_worldFreeSerialSeen = g_worldFreeSerial.load();
}

// --- particle placement with a camera the plugin can read ---
float g_cameraOrigin[3] = {0.0f, 0.0f, 0.0f};
float g_cameraAxis[9] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
const float* __fastcall CameraOrigin(void*) { return g_cameraOrigin; }
const float* __fastcall CameraAxis(void*) { return g_cameraAxis; }

Transform CameraAt(float x) {
    Transform camera{};
    camera.origin = {x, 0.0f, 0.0f};
    memcpy(camera.axis, g_cameraAxis, sizeof(g_cameraAxis));
    return camera;
}

void SetPose(unsigned char* model, float x) {
    std::array<float, 12> pose{x, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    WriteEmitterPose(model, pose);
}

void Place(unsigned char* model) {
    void* vtable[8]{};
    vtable[0x20 / sizeof(void*)] = reinterpret_cast<void*>(&CameraOrigin);
    vtable[0x30 / sizeof(void*)] = reinterpret_cast<void*>(&CameraAxis);
    void* camera[1] = {vtable};
    unsigned char context[0x130]{};
    void* cameraPointer = camera;
    memcpy(context + 0x128, &cameraPointer, sizeof(cameraPointer));
    NoteCameraOrigins(CameraAt(0.0f), CameraAt(0.1f));
    CorrectEmitterPoseNow(model, context);
}

FakeWorld* g_worldA = nullptr;
FakeWorld* g_worldB = nullptr;
unsigned char* g_model = nullptr;

void StepFlushA() { Flush(*g_worldA); }
void StepRefresh() { RefreshScreenParticlesForCamera(CameraAt(0.2f)); }

void FreshWorlds() {
    Reset();
    g_worldA = new FakeWorld();  // never freed: addresses stay unique
    g_worldB = new FakeWorld();
    Flush(*g_worldA);
    g_model = NewModel(*g_worldA, 3);
}

void TestLiveModelIsTracked() {
    FreshWorlds();
    Track(*g_worldA, g_model);
    Check(FindSourceTrack(g_model) != nullptr, "a live model that commits twice is tracked");
}

void TestDirtyModelFreedBeforeFlush() {
    FreshWorlds();
    MarkDirty(g_model);
    Unregister(*g_worldA, 3);
    FreeModel(g_model);
    Check(RunGuarded(&StepFlushA), "a dirty model freed before the flush is not touched");
}

void TestTrackedModelFreedWhileDirty() {
    FreshWorlds();
    Track(*g_worldA, g_model);
    MarkDirty(g_model);
    Unregister(*g_worldA, 3);
    FreeModel(g_model);
    Check(RunGuarded(&StepFlushA), "a tracked, dirty model freed before the flush is not touched");
    Check(FindSourceTrack(g_model) == nullptr, "the freed model's track is dropped");
}

// The entry waits while the other world flushes (a level load), the model is
// freed meanwhile, and then its own world flushes.
void TestDeferredModelFreedDuringLoad() {
    FreshWorlds();
    MarkDirty(g_model);
    for (int flush = 0; flush < 31; ++flush) {
        Flush(*g_worldB);
    }
    Unregister(*g_worldA, 3);
    FreeModel(g_model);
    Check(RunGuarded(&StepFlushA), "a deferred model freed during a load is not touched");
}

void TestDeferredEntriesDroppedOnNewWorld() {
    FreshWorlds();
    MarkDirty(g_model);
    Flush(*g_worldB);  // first flush of a new world
    Flush(*g_worldB);
    Check(g_sourceDirty.empty(), "entries of the old world are dropped when a new world appears");
}

// Two live worlds flushing in turn are not level changes.
void TestAlternatingWorldsKeepTracks() {
    FreshWorlds();
    Flush(*g_worldB);
    Track(*g_worldA, g_model);
    for (int flush = 0; flush < 50; ++flush) {
        Flush(*g_worldB);
        Flush(*g_worldA);
    }
    Check(FindSourceTrack(g_model) != nullptr, "alternating live worlds keep their tracks");
    MarkDirty(g_model);
    Flush(*g_worldB);
    Check(g_sourceDirty.size() == 1, "a dirty model waits for its own live world");
}

void TestLiveParticleIsRefreshed() {
    FreshWorlds();
    SetPose(g_model, 1.0f);
    Place(g_model);
    Flush(*g_worldA);
    Check(RunGuarded(&StepRefresh), "refreshing a live particle does not fault");
    std::array<float, 12> pose{};
    ReadEmitterPose(g_model, pose);
    Check(std::abs(pose[0] - 1.2f) < 1.0e-3f, "a live particle follows the predicted camera");
}

void TestParticleFreedWithLevel() {
    FreshWorlds();
    SetPose(g_model, 1.0f);
    Place(g_model);
    Flush(*g_worldA);
    Unregister(*g_worldA, 3);
    FreeModel(g_model);
    Check(RunGuarded(&StepRefresh), "a freed particle model is not touched");
}

// The dangerous case: still mapped and unchanged, but no longer a live model,
// and within the 100 ms expiry. Writing would corrupt whatever owns it now.
void TestUnregisteredParticleIsNotWritten() {
    FreshWorlds();
    SetPose(g_model, 1.0f);
    Place(g_model);
    Flush(*g_worldA);
    std::array<float, 12> before{};
    ReadEmitterPose(g_model, before);
    Unregister(*g_worldA, 3);
    Check(RunGuarded(&StepRefresh), "refreshing an unregistered particle does not fault");
    std::array<float, 12> after{};
    ReadEmitterPose(g_model, after);
    Check(before == after, "an unregistered, still-mapped particle model is not written");
}

// Same, but the model's whole world is gone and another one has taken over.
void TestParticleOfReplacedWorldIsNotWritten() {
    FreshWorlds();
    SetPose(g_model, 1.0f);
    Place(g_model);
    std::array<float, 12> before{};
    ReadEmitterPose(g_model, before);
    Flush(*g_worldB);
    Check(RunGuarded(&StepRefresh), "refreshing across a world change does not fault");
    std::array<float, 12> after{};
    ReadEmitterPose(g_model, after);
    Check(before == after, "a particle of a replaced world is not written");
}

// Modes 1 and 2 hand an ordinary track over to the particle path.
void TestParticleHandoverChecksRegistration() {
    FreshWorlds();
    Track(*g_worldA, g_model);
    g_screenParticleMode.store(1);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    g_screenParticles[0].model = g_model;
    g_screenParticles[0].seenCounter = static_cast<std::uint64_t>(now.QuadPart);
    Unregister(*g_worldA, 3);
    FreeModel(g_model);
    Check(RunGuarded(&StepFlushA), "handing over a freed model's track does not touch it");
    g_screenParticleMode.store(3);
}

// Untracked, committed before, and no longer listed, but still mapped: only
// the live list can tell.
void TestUnlistedModelIsNotTracked() {
    FreshWorlds();
    MarkDirty(g_model);
    Flush(*g_worldA);
    MarkDirty(g_model);
    const std::uint16_t handle = 3;
    Unregister(*g_worldA, handle);
    // Counted, because the same flush would drop a wrongly created track again.
    const std::uint64_t created = g_sourceCounters.tracksCreated;
    Flush(*g_worldA);
    Check(g_sourceCounters.tracksCreated == created,
          "a mapped model its world no longer lists is never tracked");
}

// The generation alone stops a placement, even when the world and the live
// list still look right (a placement racing with the change).
void TestPlacementOfOldGenerationIsNotWritten() {
    FreshWorlds();
    SetPose(g_model, 1.0f);
    Place(g_model);
    Flush(*g_worldA);
    std::array<float, 12> before{};
    ReadEmitterPose(g_model, before);
    g_sourceWorldGeneration.fetch_add(1);
    Check(RunGuarded(&StepRefresh), "refreshing an old-generation placement does not fault");
    std::array<float, 12> after{};
    ReadEmitterPose(g_model, after);
    Check(before == after, "a placement of an older generation is not written");
}

// Lifetime hooks: a model the engine deletes is forgotten at the next flush,
// even when a new model takes the same address and handle (AddModel reuses the
// lowest free slot), so the old track never writes into the new model.
void TestDestroyedModelReusedAtSameHandle() {
    FreshWorlds();
    Track(*g_worldA, g_model);
    Check(FindSourceTrack(g_model) != nullptr, "lifetime: the model is tracked");
    HookModelBaseDestructor(g_model);  // engine deletes it; the memory stays mapped
    // Same address, same handle, still listed: only the destructor can tell.
    Flush(*g_worldA);
    Check(FindSourceTrack(g_model) == nullptr, "lifetime: a destroyed model's track is dropped");
}

// The engine frees the whole world (same-map reload keeps the object).
void TestFreedWorldForgetsTracks() {
    FreshWorlds();
    Track(*g_worldA, g_model);
    HookFreeWorld(g_worldA->pointer());
    Check(!SourceWorldKnown(g_worldA->pointer()), "lifetime: a freed world is no longer known");
    Flush(*g_worldA);  // refilled in place
    Check(FindSourceTrack(g_model) == nullptr, "lifetime: tracks of a freed world are dropped");
    Check(SourceWorldKnown(g_worldA->pointer()), "lifetime: the refilled world is known again");
}

void TestWorldChangeForgetsPlacements() {
    FreshWorlds();
    SetPose(g_model, 1.0f);
    Place(g_model);
    g_pauseState.store(g_model);
    Flush(*g_worldB);
    bool any = false;
    for (const ScreenParticlePlacement& placement : g_screenPlacements) {
        any = any || placement.model != nullptr;
    }
    Check(!any, "a world change forgets the particle placements");
    Check(g_pauseState.load() == nullptr, "a world change forgets the pause menu");
}
}  // namespace

int main() {
    g_executableBase = 0x10000;  // only compared against, never read
    g_autoContinueLoadScreen = false;
    g_sourceLevelInstalled = true;
    g_sourceLevelTransforms = true;
    g_sourceLevelWrites = true;
    g_sourceLevelHands = true;
    g_stabilizeFirstPersonHands = true;
    g_interpolateWorldTransforms = true;
    g_originalRenderWorldFlush = reinterpret_cast<RenderWorldFlushFn>(&StubFlush);
    g_originalRenderModelMarkDirty = reinterpret_cast<RenderModelMarkDirtyFn>(&StubMarkDirty);
    // Source-level runs only with the lifetime hooks, so every test has them.
    g_originalModelBaseDestructor = &StubDestructor;
    g_originalFreeWorld = &StubDestructor;
    g_originalWorldDestructor = &StubDestructor;
    g_modelLifetimeInstalled.store(true);

    TestLiveModelIsTracked();
    TestDirtyModelFreedBeforeFlush();
    TestTrackedModelFreedWhileDirty();
    TestDeferredModelFreedDuringLoad();
    TestDeferredEntriesDroppedOnNewWorld();
    TestAlternatingWorldsKeepTracks();
    TestLiveParticleIsRefreshed();
    TestParticleFreedWithLevel();
    TestUnregisteredParticleIsNotWritten();
    TestParticleOfReplacedWorldIsNotWritten();
    TestParticleHandoverChecksRegistration();
    TestUnlistedModelIsNotTracked();
    TestPlacementOfOldGenerationIsNotWritten();
    TestWorldChangeForgetsPlacements();
    TestDestroyedModelReusedAtSameHandle();
    TestFreedWorldForgetsTracks();

    if (g_testFailures != 0) {
        std::fprintf(stderr, "%d stale-pointer checks failed.\n", g_testFailures);
        return 1;
    }
    std::printf("Stale-pointer tests passed.\n");
    return 0;
}
