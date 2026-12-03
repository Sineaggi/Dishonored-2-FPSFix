# Static world LOD selection (static RE 2026-12-03, RT thread)

Steam 1.77.9.0, nothing was run. R = read in disassembly, I = inferred. Luma paths are under
Luma-rt-reflections\Source\Games\Dishonored 2.

## Summary
The static world has no LOD field and no LOD code of its own. A "static LOD" is a separate static instance (its own
Umbra object) whose Umbra tome record carries a distance range; the Umbra portal query drops objects outside
their range, so their per-frame visible byte stays 0. The only engine input is one float, the distance scale.
The cvar text says so: r_lodZoomMultiplicator = "Zoom multiplicator for static LODs" (R, string + single code read).

## Chain (R)
1. RenderSingleView 0x3522A6..0x352308: lod = min(view+0x3A6C (fovX) / ([0x39A40CC] ark_fieldOfView * [0x1AD188C]), 1)
   * r_lodZoomMultiplicator [0x32FBF4C], snapped to 1.0 when |lod-1| < [0x1AE8A78]; stored at gather param+0x38.
   0x3522D1 is the cvar's only code read (riprefs 32FBF20..32FBF78: the other three are registration lea's).
2. GATHER_UMBRA 0x31C710 passes param+0x38 (0x31CAF7) and 1/(w*h) (0x31CA24) to the query driver 0x37EF90.
3. 0x37F054: Umbra ObjectDistanceParams ctor 0xA6FB60 {+0 vec3 reference, +0xC float scale, +0x10 bool hasReference,
   +0x14 float minContribution} (all zero); 0x37F070 -> 0xA76370 sets +0xC = lod when lod != 1.0; 0x37F081 -> 0xA763B0
   sets +0x14. The object is the 6th argument of queryPortalVisibility 0xA73820 ([ctx+0x28], 0x37E5DE).
   GATHER_CASTERS 0x330E53/0x330E6C does the same for the shadow culler with param float +0x10.
4. Portal culler init 0xA81500: +0x18 = tome + [tome+0x44] (object bounds, 0x18 each), +0x28 = tome + [tome+0x48]
   (object distance records, 0x20 each; offset 0 = the tome has none) (0xA81937..0xA8196D). scale = params+0xC if > 0
   else 1.0; culler+0x160 = scale^2 x4 (0xA81988..0xA819AA). Reference point culler+0x170 = params+0 if params+0x10,
   else the camera position camera+0x4A0 (0xA81A0C..0xA81A96); the engine never sets a reference, so it is the camera.
   culler+0x1C8C = minContribution.
5. Per candidate object (0xA82DE7..0xA82E5A), record r = {float4 mn (xyz, w = near), float4 mx (xyz, w = far)}:
   p = clamp(ref, mn, mx); D = |p - ref|^2 (w lane masked by [0x1AE3E80]) * scale^2;
   **culled if far <= D or D < near** (cmpleps/cmpltps/orps/movmskps), i.e. near and far are squared distances from
   the reference point to the record's box. A culled object is only marked processed (counter +0x28).
6. umbraJob 0x37E1D0 (0x37E6C0..0x37E801): each visible Umbra object index -> its engine instance list
   (table [ctx+0x30] = arkStaticWorldModel+0x408, 0x20 per object: int* +0, count +8, loaded at 0x2982ED..0x2983C4)
   -> visible byte [ctx+0x38][inst] = 1, and two per-instance floats ([ctx+0x40], [ctx+0x48]) from the Visibility
   outputs set by 0xA76410 / 0xA763F0 (I: object distance and contribution).
7. The static pass rule 0x339160 and all recorders only read those visible bytes (static-pass-classification.md).

## What the level file holds (loader 0x297DBD..0x298461) (R)
- Draw entry (model+0x228, 0x20): +0 firstInstance, +4 endInstance, +8 surfaceIndex, +0xC int flags, +0x10 bit0,
  +0x18 material. No LOD index, no distance.
- Instance record (model+0x390, 0x20): +0 AABB (6 floats), +0x18 int id, +0x1C u16 runtime (-1), +0x1E u16.
- model+0x3A8: 4 int lists (darkvision layers, frustum + size test in 0x31CBB1). model+0x3E0: shadow proxy groups.
  model+0x408: Umbra object -> instances. model+0x418: instances tested with testAABBVisibility (not in the tome).
So every LOD of an object is in the instance buffer and in the draw list all the time (I: one entry per LOD mesh,
since an entry is one surface + material).

## entry+0xC bit0 (R for the code, I for the meaning)
The "all instances visible" static pass 0x32DE00 (no Umbra; callers 0x35F7C9, 0x3733EA) sets every visible byte,
then clears every instance of entries with **entry+0xC bit0** (0x32E0F7..0x32E134) and the shadow proxy keys
(0x32E160). A pass without the Umbra distance test would draw all LODs at once, so this bit most likely marks
the entries that are not the base set (lower LODs / massive LOD). The fix exports entry+0x10 bit0
(kStaticDrawEngineFlag) but not entry+0xC. To confirm: dump entry+0xC for a level and compare with the tome ranges.

## Luma today (R, source)
- rtao_capture.cpp:5262-5285 (AddEngineGeometry) adds every instance [info.first, info.end) of every scanned entry.
- rtao_capture.cpp:7079-7101 (a captured static draw) also adds every instance of the entry, not the drawn ones.
- Nothing removes an instance when the game stops drawing it. So all LODs of an object sit in the TLAS together and a
  ray returns the nearest shell: "our surface slightly nearer than the game's depth".

## How to select the game's LOD
- Exact, also off screen: per static instance, its Umbra object (invert model+0x408) -> tome record
  (tome + [tome+0x48] + 0x20*object) -> visible iff near <= dist2(cameraPos, box)*lod^2 < far, lod from step 1.
  tome = qword at the gather param (+8) (tag 0xA4719E7A in task+0xE0; 0x31C7FA, 0x31CB18) (R) = [world+0x20530]
  (section "Reaching the tome" below). Needs a new export in the fix (section "Proposed export"), constant per level.
- Per frame, visible only: the main-view visible bytes (param+0x18 idList<byte>, 0x31CD2F) or the instance ids of the
  main-view draws, which Luma already has (DrawOwner kind 2 instance_ids, rtengine_models.h:470-476). These also
  contain occlusion and frustum culling, so they cannot choose a LOD for an object that is not drawn.
- Static approximation: keep only entries with entry+0xC bit0 clear (if the meaning above holds).

## Other causes of "ours nearer" checked
- Depth bias: the depth recorders copy the material's whole 0x24-byte state block (mat+0x2C8..+0x2E8, e.g. 0x29B782)
  and the depth override 0x293400 changes only +0, +0x10, +0x14; DepthBias +0x18 / clamp +0x1C / slope +0x20 stay the
  material's (R). A material with a bias moves the game's depth, not ours (per-material data, not read here).
- Streams: depth uses stream 0 only, float3 stride 12, the same buffer Luma reads (static-world-decl.md).
- Vertex shader: wind (needsWind entries, handled apart) and the spline buffer model+0x100 (not examined).

# Exact data and test for the export (static RE 2026-12-03, second pass)

Both builds, nothing run. Steam 1.77.9.0 (sha256 B671F824...) and GOG 1.77.9.0 (TimeDateStamp 0x5C050611, sha256
C3150F9F...; M:\d2gog_test\Dishonored2.exe is the same file as the GOG Galaxy one). Every structure offset below is
the same on both builds (each witness instruction was read on both); only code and data addresses differ. M = measured
by parsing level files from base\game*.resources (tools/d2res.py): dunwall_escape_tower_p and dunwall_escape_streets_p,
.tome and .bwm.

## 1. Tome header and object distance record (R + M)
The tome is the loaded `<map>.tome` file, used in place (Umbra ImpTome, magic 0xD6000012, little endian).

| Offset | Type | Field | Witness (Steam / GOG) |
|---|---|---|---|
| +0x00 | u32 | magic: high word 0xD600, low word version 0x12 | 0xA766C0 / - ; M |
| +0x08 | u32 | size in bytes (= file size, M) | 0xA76757 |
| +0x0C | float | lodBaseDistance (8.0, M); only feeds the tree descent threshold | 0xA819BF / 0xC4D28F |
| +0x40 | i32 | **numObjects** | `cmp esi,[rdi+40h]` 0xA76875 / 0xC42145 ; M |
| +0x44 | u32 | offset of object bounds, 0x18 each (float mn[3], mx[3]); 0 = none | 0xA8193D / 0xC4D20D |
| +0x48 | u32 | **offset of object distance records, 0x20 each; 0 = none (then no distance test)** | 0xA8195A / 0xC4D22A |
| +0x4C | u32 | offset of user-id start table (numObjects+1 ints); 0 = one id per object (M: 0) | 0xA767F1 |
| +0x50 | u32 | offset of user ids (i32 each) | 0xA7688B |
| +0x68, +0x6C | i32, u32 | gate count, offset of gate ids | 0xA765A0 |

Distance record, index = Umbra object index (same index as the bounds table and the processed bit vector; the
cell-local index is remapped first when culler+0xB40 is set, 0xA82C9F..0xA82CBD):

| Offset | Type | Field |
|---|---|---|
| +0x00 | float[3] | box min (world space, same space as the camera position; metres) |
| +0x0C | float | **near2**: squared near distance, not scaled |
| +0x10 | float[3] | box max |
| +0x1C | float | **far2**: squared far distance, not scaled |

The records are read with movaps (16-byte aligned in memory). The box is the distance box, not the object's bounds:
only about 5% of objects have the two equal (M); all LODs of one group carry the same box, so they switch at the same D
(M, tower: 3668 boxes hold a chain 0 -> f1 -> ... -> +inf; the other 450 shared boxes hold several objects per step
with the same ranges).
Measured values: near2 = 0 for the first LOD; far2 = +inf for the last LOD of a chain and FLT_MAX for objects with no
range; finite values are squares of 2, 4, 6, 8, 10, 11, 15, 20, 25, 30, 40, 45, 50 ... 95. In the streets level
1733 boxes hold one ranged object alone (no other LOD: it only disappears).
Object count: tome+0x40; the engine's own table model+0x408 has the same count (model+0x410 & 0xFFFFFF) (M).

## 2. Reaching the tome at any time (R)
```
game  = [exe + 0x39A5290]            (GOG: [exe + 0x2710D68], stored at 0xA2FABF; see notes/gog-port.md for FPS-fix's 0x288D608)
world = [game + 0x1E8940]            (getter 0x8A8E30 / GOG 0xA3EEE0)
tome  = [world + 0x20530]            (= [[world + 0x811B0] + 0x2050], the pointer the query uses)
model = [world + 0x20518]            (arkStaticWorldModel = [[world + 0x811B0] + 0x2060])
records = tome + [tome + 0x48], count = [tome + 0x40]
```
The fix already holds `world` and `world_model` (D2RWStaticWorld), so it needs only world+0x20530.
Lifetime: written once per level load by idRenderWorldLocal::InitFromMap (0x23A76A / GOG 0x2A4B19; copied to U+0x2050 at
0x23A7B5 / 0x2A4B68, model at 0x23A990 / 0x2A5113), zeroed and then freed in the world reset (0x237D8F..0x237DA9 / GOG
0x2A1544..0x2A1570) and by the U clear 0x376790. Nothing writes the tome's contents after load. So it is valid exactly
while D2RWStaticWorld's world_generation is: copy or publish it in the same place the static world is published.
A null tome (or tome+0x48 == 0) means the level has no ranges. Per frame the render thread gets the same pointer from
U+0x2050 at 0x351827 / GOG 0x3E6CFB and puts it at gather param+8 (0x35226C / 0x3E7884).

## 3. Instance -> Umbra object (R + M)
arkStaticWorldModel+0x408 is the reverse table, indexed by Umbra object:
```
model+0x408: elem* data;  model+0x410: u32 count (low 24 bits) = tome numObjects;  model+0x414: capacity << 8
elem (0x20 bytes): int* ids (+0);  u32 n (low 24 bits) (+8);  capacity << 8 (+0xC);  +0x10..+0x1F not read by the job
model+0x418: int* ids;  model+0x420: u32 count (low 24 bits)   -- instances that are in no tome object
```
Loader 0x2982ED..0x29845E / GOG 0x30AC0D..: file = i32 objectCount, per object i32 n then n x i32, then i32 m and
m x i32 for +0x418; the block is the last thing in the .bwm (M) and is read only when the file has Umbra data.
User: umbraJob 0x37E6C0..0x37E801 / GOG 0x423340: for each visible object, `[[ctx+0x38]][ids[k]] = 1`.
- ids[k] is the **static instance index**: the index of the visible byte array, the index the draw entries' ranges
  [entry+0, entry+4) are tested with (0x339260 loop; 0x32E0FF..0x32E134), and the index of the 48-byte instance buffer
  record. That is the `i` of StaticRows(i) / StaticKey(i) and the fix's kind 2 `instance_ids` (rtengine_models.h:415).
- **Several instances per object**, not one: M tower level 19103 objects for 21455 instances: 16632 objects with 1,
  1993 with 2, 232 with 3..7, 239 with 0; streets 39877 objects, 48993 instances, up to 15 per object.
- **Each instance is in at most one object** (M, both levels; the format would allow more). So instance -> object is a
  plain array.
- Objects with n = 0 (239 / 345) are not static geometry (the job sends their tome user ids to the "unmapped" list);
  all have no range (M).
- Instances in no object: 27 (tower) and 304 (streets) of the ids below the highest mapped one, and +0x418 is empty in
  both (M). The main view's
  Umbra query can never set their visible byte (I: drawn only by passes that do not use it, e.g. 0x32DE00).
  An exporter must give them "no object", and RT should treat them as not selected by the main view.

## 4. The per-frame test, exactly (R, both builds byte-identical apart from rip displacements)
Scale (RenderSingleView 0x3522A6..0x352308 / GOG 0x3E78C4..0x3E7926), all float32, in this order:
```
V     = the view object ([rbp-0x18] = [frame+0x5FA340], the task+0x70 of the pass tasks)
a     = [exe+0x39A40CC / GOG 0x3BFCD0C] (ark_fieldOfView, degrees, cvar object 0x39A40A0 / 0x3BFCCE0, float at +0x2C)
        * [exe+0x1AD188C / GOG 0x2071458]                    (0x3C8EFA35 = pi/180)
lod   = min([V+0x3A6C] / a, 1.0f)                            (V+0x3A6C = fovX in radians; minss: a NaN gives 1.0)
lod   = lod * [exe+0x32FBF4C / GOG 0x359F84C]                (r_lodZoomMultiplicator, cvar object 0x32FBF20 / 0x359F820, default 1)
if (fabsf(lod - 1.0f) < 1.1920929e-07f) lod = 1.0f           (comiss eps,|d|; jbe keeps lod)
if (V == null) lod = 1.0f
param+0x38 = lod
```
fovX is in radians: the same field feeds BuildProjection 0x3742B0 as tan(fov * 0.5) and the override path 0x375874
writes degrees * pi/180 into it (R for those two, I that the normal copy is the same unit). So lod < 1 only when the
view is narrower than ark_fieldOfView (zoom); a wider view is clamped to 1.
Driver (0x37F059..0x37F075 / GOG 0x422BDF..0x422BFB): the scale is handed to Umbra only if lod != 1.0f; culler init
(0xA81988..0xA819AA / GOG 0xC4D258..0xC4D27A): `s = (params && 0 < params.scale) ? params.scale : 1.0f; s2 = s * s`.
Reference point (0xA81A0C..0xA81A96): the engine never sets one, so it is the Umbra camera position =
(V+0x749C, V+0x74AC, V+0x74BC) + (V+0x3B14, +0x3B18, +0x3B1C) (0x31C893..0x31C97C / GOG 0x3AEA2B..0x3AEA64): the
translation column of the camera-to-world matrix V+0x7490 plus the view's origin offset.

Per object (0xA82DE7..0xA82E5A / GOG 0xC4E6B7..0xC4E72A):
```
p  = min(r.mx, max(r.mn, cam))            per component: the nearest point of the box (the camera itself when inside)
d  = p - cam
D  = (d.y*d.y + d.x*d.x + d.z*d.z) * s2   squared distance to the box, scaled; this addition order
out_of_range = (r.far2 <= D) || (D < r.near2)       cmpleps far,D ; cmpltps D,near
```
So an object is in range iff near2 <= D < far2: near inclusive, far exclusive, which makes a chain's LODs exclusive
of each other (far2 of one = near2 of the next, same box). Inside the box D = 0, so only the near2 = 0 LOD is in
range. A NaN compares false twice, i.e. in range. No centre point, no sqrt, no bias.
The test runs only when tome+0x48 != 0 (flag at 0xA8292E) and before any visibility test; an object that fails is
marked processed for that query job and never reaches the frustum / occlusion tests.

Other things that can hide an in-range object (all R):
- Hysteresis: none. The test is stateless; the only per-object state is the per-query processed bit. No fade.
- Forced LOD cvars: none for the static world. r_lodZoomMultiplicator is the only cvar in the path; the `lod_dist_*`,
  `lod_forcevisibledistance`, `mdnt_minDistanceForLod` cvars and arkCpntLODDriver belong to entities.
- Contribution cull (0xA83976 / GOG 0xC4F246): after the distance test, an object whose clipped screen rect area is
  below 25.0 / (V+0x784C * V+0x7848) (const 0x1B26850 / GOG 0x20717E8; i.e. 25 pixels) is dropped. View dependent, not
  a LOD choice, and it cannot be evaluated for off-screen objects; RT should ignore it.
- Frustum, portal and occlusion culling (the rest of the query), and the `umbra_skipOcclusion` fallback 0x28C920 (not
  examined: I that it bypasses the tome and so the ranges).
- Shadows: GATHER_CASTERS builds its own ObjectDistanceParams (0x330E53 / GOG 0x3C6AF3) from its param float +0x10; its
  source was not traced, so the shadow view may use another scale than the main view.

## 5. Proposed export (D2RW snapshot)
Per object plus an instance -> object index: smaller than per instance (objects are fewer than instances and the
records can be the tome's own memory) and it keeps the group identity.
```c
// D2RW_GetStaticLod v1. Constant while D2RWStaticWorld::world_generation is; publish and retire it with the static world.
struct D2RWStaticLodObject           // the tome distance record, verbatim (tome + [tome+0x48] + 0x20 * object)
{
   float box_min[3];  float near2;   // squared, unscaled
   float box_max[3];  float far2;    // squared, unscaled; +inf or FLT_MAX = no far limit
};                                   // 32 bytes
struct D2RWStaticLod
{
   uint32_t version;                 // 1
   uint32_t world_generation;        // = D2RWStaticWorld::world_generation
   uint32_t object_count;            // [tome+0x40]; 0 = no tome or [tome+0x48] == 0 (every instance in range)
   uint32_t instance_count;          // = D2RWStaticWorld::instance_count
   const D2RWStaticLodObject* objects;   // [object_count]
   const uint32_t* instance_object;      // [instance_count]: Umbra object of static instance i, 0xFFFFFFFF = none
   volatile uint32_t sequence;       // as in D2RWStaticWorld
   float scale;                      // per frame: the main view's param+0x38 (section 4), 1.0 when not known
   float camera[3];                  // per frame: the reference point of section 4
};
```
- instance_object: fill with 0xFFFFFFFF, then for o < [model+0x410] & 0xFFFFFF, for k < n(o): instance_object[ids[k]] = o
  (skip ids >= instance_count). Built once per world generation.
- scale: either the fix computes section 4's expression at the point where it snapshots the main view, or it copies
  param+0x38 at the gather (rdi+0x38 at 0x31CAF7 / GOG 0x3AEBE5). camera: the fix's main view camera position if it
  is that sum, else the three sums above. Both belong to the same frame as the view snapshot RT already reads.
- Reader: `o = instance_object[i]; if (o >= object_count) -> not selected by the main view (section 3, last point);
  else in range iff !(far2 <= D) && !(D < near2)` with D from section 4, s2 = scale > 0 ? scale*scale : 1, float32,
  no FMA contraction.
Header entries for byte checks (gen/d2_addresses.h): D2A_*_3522A6 (scale math), *_A82DE7 (range test), *_A81937
(culler init), *_23A7AE (tome pointer), *_2982ED (model+0x408 loader), *_37E6C0 (object -> instance map); the cvar
floats and constants were already there (D2A_kLodZoom_*, D2A_kFov_*, D2A_kFovK_*, D2A_kEps_*, D2A_kOne_*, D2A_kPixK_*,
D2A_idGameLocal_pointer_*). Their source rows: gogmap/inventory_zstaticlod.tsv.
