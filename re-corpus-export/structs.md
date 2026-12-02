# Known layouts

Dishonored2.exe Steam 1.77.9.0 (build 17576867). Offsets are from the object start. Evidence tags: **C** = read in code or disassembly, **M** = measured at runtime, **I** = inferred. A doc that does not mark a fact, and facts that come only from the FPS-fix source, are tagged I. Sources: the FPS-fix thread docs (`entitydef-findings-steam.md` = ED, `render-world-for-rt.md` = RW, `lifetime-findings.md` = LF, `camera-cut-findings.md` = CC, `memory-probe-lifetime-spec.md` = MP, `doom-tick-comparison.md` = DT) and `d2_high_fps_fix.cpp` (cpp:line). GOG struct offsets match Steam; function addresses do not.

## idRenderModel (static size 0x1CD0; vtables 0x1B0DD88 static, 0x1B0D628 skinned), from 0x235680, 0x235880, 0x31AD30, 0x319560

| Offset | Field |
|---|---|
| +0x0 | Vtable. Static 0x1B0DD88, skinned 0x1B0D628, particle 0x1B068B8, assembly 0x1B03BC8, volumetric 0x1B10488, fog 0x1B103A8, GUI 0x1B078C8, imposter 0x1B083C8 (C, RW §1). Also swarm 0x1C44AB8 and base 0x1B08128 (I, cpp:9321) |
| +0x20 | float4x4 world matrix, built by Commit from origin/axis/scale (C, ED §1; RW §1; cpp:356) |
| +0x60 | Previous world matrix, copied from +0x20 by the cull job at 0x31B7D0, visible models only (C, ED §3/§6; cpp:357) |
| +0xA0 | Inverse world matrix, via 0x10A920 (C, ED §1; cpp:358) |
| +0xE0 | Previous inverse (C, ED §3; cpp:359) |
| +0x120 | View x model, built per view by the cull job via 0x340410 (C, ED §3; cpp:360) |
| +0x160 | Previous view x model (C, ED §3; cpp:361) |
| +0x1A0 | MVP (C, ED §3; cpp:362) |
| +0x1E0 | Previous MVP (C, ED §3; cpp:363) |
| +0x220 | Source the interaction list is rebuilt from (via 0x2350C0) (C, ED §2) |
| +0xD30 | Interaction list, count at +0xD38, stride 0xB0, rebuilt on every transform commit (C, ED §2; RW §1) |
| +0x1840 | World AABB min (vec4). Gameplay reads it back through 0x8780D0/0x878230, so never write it (C, ED §2/§5; RW §1) |
| +0x1850 | World AABB max (vec4) (C, ED §2; RW §1) |
| +0x1860 | Tick origin vec3, written by entity Present. Gameplay reads it back (C, ED §1/§5; RW §1; cpp:8477) |
| +0x186C | Tick axis 3x3 (to +0x188F) (C, ED §1; cpp:8478) |
| +0x1890 | Tick scale vec3 (to +0x189B) (C, ED §1; RW §1) |
| +0x18A0 | Skinned only: skin remap material list, idList (data +0, count +0x8 low 24 bits) (I, cpp:9998,10090) |
| +0x18B4 | float projScale. P is rebuilt per model when != 1 (I, cpp:9530,9835) |
| +0x18B8 | float depth hack. A value in 0..100 means a first-person model (C, RW §1; cpp:364) |
| +0x18BC | u8 drawFlags: 0x40 identity, 0x80 screen/GUI, 0x20 camera-relative (I, cpp:9519,9833) |
| +0x18BD | u8 drawFlags2: bit0 billboard (0x340970) (I, cpp:9524,9834) |
| +0x18C0 | maxVisibleRange inflate, per-prop draw distance; also inflates the sphere radius (C, ED §2; RW §1) |
| +0x1930 | Linked model. The flush helper 0x2395A0 commits it with its owner's flags, without a MarkDirty of its own; purpose unknown (C, ED §1/§8; RW §1; cpp:372) |
| +0x1950 | Decl/params, read by Commit for LOD (C, ED §2; RW §1) |
| +0x1BD8 | Bounding sphere (to +0x1BE4), used for culling (C, ED §2; RW §1) |
| +0x1BF8 | Owning idRenderWorldLocal* (C, ED §1; RW §1; cpp:366) |
| +0x1C00 | **CONFLICT.** ED §8 / RW §1: per-light shadow list, stride 0x80, walked by 0x31A510 (C). cpp:9967-9988: surface list idList (data +0, count +8 low 24 bits) with 0x80-byte surfaces (see "Render-model surface entry"). For skinned models it is filled only when drawn (0x25E4D0) (I) |
| +0x1C10 | u8 LOD, written by Commit from the decl (C, ED §2; RW §1). How the cull job uses it is I |
| +0x1C14 | float written next to the LOD byte (C, ED §2) |
| +0x1C18 | u16 handle into world+0x20538 (C, ED §1; RW §1; cpp:367) |
| +0x1C2C | float m_timeOffset, the shader localTime offset (I, cpp:9537,9824) |
| +0x1C30 | Flags. Commit ORs in 4 (C, ED §2; RW §1). Bit 4 m_mayBeDrawn, bit 5 m_mayCastShadows (getters 0x990450/0x990460) (I, cpp:9295) |
| +0x1C31 | Flags: bit1 mirrored (det<0), bit7 has transform (C, ED §2). Bits 4-6: shader timeScale index, (b>>4)&7 (I, cpp:9825) |
| +0x1C50 | Owner/model asset; local bounds at owner+0x3C (C, ED §2; RW §1; cpp:365) |
| +0x1C60 | u8 assembly-part byte, set to 1 on parts (C, ED Assemblies; RW §1; cpp:374) |

## arkSkinnedRenderModel extension (size 0x2130; vtable 0x1B0D628), from 0x25F930, 0x25ED30, 0x25E4D0

| Offset | Field |
|---|---|
| +0x1C40 | Visible mesh pointers, [model+0x1C40+8i] for i < +0x1F40 (current LOD, masks applied) (I, cpp:9995,10099) |
| +0x1E40 | int32[64] m_originalMeshIndex: running mesh number per visible mesh (I, cpp:10113,10214) |
| +0x1F40 | int32 m_numVisibleMeshes (clamped to 64 by the mod) (I, cpp:10086,10213) |
| +0x1F50 | Per-LOD cloth triangle lists, idList stride 16 (data +0x1F50+16*lod, count +0x1F58+16*lod), lod 0..5 (I, cpp:10095) |
| +0x1FB0 | Pose upload flags (I, cpp:396) |
| +0x1FB1 | Pose pending byte; the pose-upload prologue tests `cmp byte [rcx+0x1FB1],0` (I, cpp:397,288) |
| +0x1FB2 | u8 current joint buffer index (I, cpp:10210) |
| +0x1FB3 | u8 previous joint buffer index (I, cpp:10211) |
| +0x1FB8 | int32 m_currentLodIndex (I, cpp:10088,10212) |
| +0x1FE0 | True joint count (C, RW §1; cpp:398) |
| +0x1FE8 | Model asset (C, RW §1; cpp:401) |
| +0x1FF0 | u64 body-part mask. Bit id keeps parts with that id (I, cpp:9997,10089) |
| +0x1FF8 | CPU pose list, an idJointMat array (C, RW §1; cpp:399,10208) |
| +0x2000 | Padded joint count, low 24 bits (I, cpp:400,10209) |
| +0x2008 | Joint ID3D11Buffer* [0]; buffer [1] at +0x2008+0x38. Each holds idJointMat 3x4 floats, 48 B (I, cpp:10206) |

## Skinned mesh (walk from model+0x1C40), from 0x25ED30, 0x25E4D0

| Offset | Field |
|---|---|
| +0x28 | Material, used when the skin remap (+0x18A0) has no entry (I, cpp:9999,10108) |
| +0x5C | u32 joint offset (mtxOffset), set to 0 for cloth (I, cpp:9999,10111) |
| +0x90 | Geometry (idTriangles*), replaced by the cloth triangles when the running number has cloth (I, cpp:9999,10110) |
| +0xA8 | Body parts array, 12-byte entries {u32 id, start, count} (I, cpp:9996,10123) |
| +0xB0 | Body part count, low 24 bits. A run of kept parts becomes one surface (I, cpp:9996,10124) |

Cloth decl: **CONFLICT** inside cpp. The walk comment (cpp:10001) says cloth triangles use "decl 10". D2RWSurface (cpp:9384) and the kD2VertexDecls comment (cpp:9479) say cloth is decl 11 (POSITION1 = previous position, which matches table entry 11 = kD2Decl9).

## Render-model surface entry (stride 0x80, list at model+0x1C00), from cpp:9967

| Offset | Field |
|---|---|
| +0x0 | Material (idMaterial*) (I, cpp:9985) |
| +0x30 | Geometry (idTriangles*) (I, cpp:9982) |
| +0x58 | u32 joint offset (I, cpp:9987) |
| +0x5C | u32 first index (I, cpp:9987) |
| +0x60 | u32 index count; 0 = whole geometry (I, cpp:9988) |

## idTriangles / geometry (vertex declarations), from 0x2BB720, 0x2D0DC0

| Offset | Field |
|---|---|
| +0x34 | u32 whole index count (I, cpp:9951) |
| +0x38 | u32 vertex count (I, cpp:9936) |
| +0x70 | CPU vertex decl*; decl id at decl+0x12 (I, cpp:10046) |
| +0x90 | GPU vertex decl*; u16 engine decl id at decl+0x12, 0..12 (I, cpp:9939-9940) |
| +0x98 | u32 topology index 0..4, mapped through the table at 0x1B14D08 (I, cpp:9937) |
| +0x9C | u8 index size: 4 = R32_UINT (DXGI 42), else R16_UINT (57) (I, cpp:9945) |
| +0xA0 | Vertex stream views, 0x20 bytes each (I, cpp:9953) |
| +0xA8 | u8 stream count (I, cpp:9954) |
| +0x298 | Index buffer view (0x20-byte view) (I, cpp:9943) |

Buffer view (0x20 bytes): +0x0 arkBuffer* (whose +0 is the ID3D11Buffer*), +0x10 byte offset, +0x18 stride (I, cpp:9920).

Vertex declaration lists (manager+0x138+0x10*k, built by 0x2D0DC0). Engine id i uses list k = [0,1,4,5,7,10,11,12,2,6,8,9,3][i]. Ids 3/4/9/10 are skinned (4 or 8 bones, single or split stream), 8 is the static world split stream and 11 is cloth. Elements are (semantic, index, DXGI format, byte offset, slot) (I, cpp:9399-9482):

| Offset | Field |
|---|---|
| id 0 | POSITION0 fmt16 @0 s0 |
| id 1 | POSITION fmt6 @0; TEXCOORD0 fmt34 @12; TEXCOORD1 fmt34 @16; NORMAL fmt31 @20; TANGENT fmt31 @24; COLOR fmt28 @28 (slot 0) |
| id 2 | as id 1, plus TEXCOORD0 again at @12 (fmt34), TEXCOORD4 fmt10 @12, TEXCOORD5 fmt10 @32 (list k4) |
| id 3 | id 1 layout with SKINWEIGHTS0 fmt28 @28, SKININDICES0 fmt30 @32 (list k5) |
| id 4 | SKINWEIGHTS0/1 @28/@32, SKININDICES0/1 @36/@40 (list k7) |
| id 5 | POSITION fmt6 @0, NORMAL fmt6 @12 (list k10) |
| id 6 | POSITION @0, TEXCOORD0 fmt16 @12, NORMAL fmt31 @20, COLOR fmt28 @24 (list k11) |
| id 7 | 64-byte vertex: POSITION, TEXCOORD0/1, COLOR fmt31 @20, NORMAL @24, TANGENT @28, SKINWEIGHTS0 @32, SKININDICES0 @36, SKINWEIGHTS1 @40, SKININDICES1 @44, TEXCOORD4 @48, TEXCOORD5 @56 (list k12) |
| id 8 | Split: POSITION s0; TEXCOORD0/1 s1 @0/@4; NORMAL s1 @8; TANGENT s1 @12; COLOR s1 @16 (list k2) |
| id 9 | Split skinned: POSITION s0; TEXCOORD s1; NORMAL s2; TANGENT s3; SKINWEIGHTS0 @0 s4; SKININDICES0 @4 s4 (list k6) |
| id 10 | Split skinned 8 bones: weights/indices 0/1 in s4 @0/@4/@8/@12 (list k8) |
| id 11 | Cloth: POSITION0 s0, POSITION1 s1 (previous position), TEXCOORD0/1 s2, NORMAL s3, TANGENT s4 (list k9) |
| id 12 | id 1 layout plus TEXCOORD3 fmt28 @32 (list k3) |

## idMaterial and material parameter block, from 0x342740, 0x2BD380, 0x2C3630

| Offset | Field |
|---|---|
| +0x8 | const char* decl name (I, cpp:9918) |
| +0x48 | u32 materialFlags (bytes +0x48..+0x4B). +0x48 bit0 clear = not drawn by the game; +0x48 bit6 = wind-animated (I, cpp:9915,10968-10970) |
| +0x4A | bit0/bit1 useSkinning/useSkinning8 (materialFlags bits 16/17) (I, cpp:9385,10860) |
| +0x4B | bit4 alpha test ("alphatest" program option, ref 0.5, r_DefaultAlphaTest) (I, cpp:10971,15495) |
| +0x70 | Parameter block: +0x00 values* (16 bytes each), +0x10 u16 global parameter indices*, +0x18 count (low 24 bits) (I, cpp:15428,15473) |
| +0x90 | Per-effect blocks (not followed) (I, cpp:15480) |

Parameter decl (table pointer at exe+0x32F3538; decl[i] = table+0xC290+8*i, i < 0xC27): +0x8 name, +0x48 global index, +0x4C type (low 4 bits; 1/2 = texture), +0x50 default value. The diffuseMap decl pointer is at exe+0x229CB68 (I, cpp:9684-9690, 15475-15513). A texture value starts with arkImageView*: +0x0 idImage*, +0x30 SRV (created lazily). idImage+0x130 is the ID3D11Resource (I, cpp:15477-15479).

## idRenderWorldLocal (vtable 0x1B08868), from 0x239180, 0x238C20, 0x2388B0

| Offset | Field |
|---|---|
| +0x8 | u16 per-handle dirty flags, world+8+handle*2. MarkDirty ORs them in, the flush snapshots and clears them (C, ED §1; RW §1) |
| +0x7808 | Dirty list B (all dirties) data; count at +0xF018 (C, ED §1; RW §1) |
| +0xF020 | Dirty list A (flag 8, view-dependent, vtbl+0xC8) data; count at +0x16830 (C, ED §1; RW §1) |
| +0x16838 | Removal queue filled by 0x2388B0; count at +0x1E048 (C, LF Removal) |
| +0x204B0 | Async world job, synced and restarted by the flush (C, ED §1/§4) |
| +0x20518 | arkStaticWorldModel* (level geometry) (I, cpp:11022) |
| +0x20538 | idRenderModel** live model list, indexed by u16 handle (C, ED §1; RW §1; cpp:368) |
| +0x20540 | List count, low 24 bits (mask 0x00FFFFFF). The mod clamps it to 0x10000 (C, RW §1; cpp:370) |
| +0x3E548 | AddModel spin lock (C, LF) |
| +0x3E550 | Per-handle SoA bounds (C, ED §2; RW §1) |
| +0x7A560 | Per-handle class/state byte (3 or 7) (C, ED §1; RW §1) |
| +0x811B0 | Spatial tree, updated by 0x1C00D0 once per flush (C, ED §1; RW §1) |
| vtbl+0x98 | AddModel 0x238C20 (C) |
| vtbl+0xC8 | List-A processing (C, ED §3) |
| vtbl+0xD8 | Flush 0x239180; slot address 0x1B08940 (C) |
| vtbl+0xF8 | Called per interaction entry in the relink (C, ED §2) |

RemoveModel: RW §1 says "not found". LF says there is none: removal is MarkDirty flag 0x80 ("model slot +0x30 marks it"), deferred into the flush (C).

## arkRenderModelAssembly (vtable 0x1B03BC8), from 0x1BC1F0, 0x1BD1B0, 0x1BF560

| Offset | Field |
|---|---|
| +0x1C40 | Part list: pointers at +0x10, count at +0x18 (C, ED Assemblies) |
| part-local stride 0x3C | Part-local transforms composed by 0x1BF560 (C, ED Assemblies) |

## arkStaticWorldModel (world+0x20518), from cpp:10954

| Offset | Field |
|---|---|
| +0x8 | Stream buffers, 0x38 stride (ID3D11Buffer* at +0 of each); count at +0x10 (I, cpp:11110-11112,11164) |
| +0x88 | Shared index buffer ID3D11Buffer* (I, cpp:11109) |
| +0xC0 | Embedded instance arkBuffer (starts with ID3D11Buffer*), 48-byte 3x4 records (I, cpp:11090,11097) |
| +0xD0 | u32 instance stride (0x30) (I, cpp:11098) |
| +0xD4 | u32 instance count (I, cpp:11099) |
| +0xF8 | Instance arkBufferView (0x28 bytes); its +0 must be world model +0xC0 (I, cpp:11092) |
| +0x100 | Spline arkBuffer (24-byte splineInfos) (I, cpp:11100) |
| +0x140 | Instance index arkBuffer (per-frame visible list) (I, cpp:11101) |
| +0x188 | Wind arkBuffer (vegetation) (I, cpp:11102) |
| +0x218 | Surface infos, 0x50 each; count at +0x220 (I, cpp:11103) |
| +0x228 | Draw entries, 0x20 each; count at +0x230 (I, cpp:11105) |

Draw entry (0x20): +0x0 firstInstance, +0x4 endInstance, +0x8 surfaceIndex, +0x10 bit0 engine flag (meaning unknown), +0x18 material. Surface info (0x50): +0x0 per-stream offsets idList (count +0x8), +0x18 strides idList (count +0x20), +0x38 index byte offset, +0x40 index count, +0x44 topology index (table at 0x1B11318), +0x48 bit0 set = R16 indices (I, cpp:11119-11152).

## viewDef / renderView_t (main view passed to 0x3586A0 in rdx), from 0x3586A0, 0x340410, 0x31AD30

| Offset | Field |
|---|---|
| +0x39D0 | Embedded renderView_t (I, cpp:9572,9601) |
| +0x39D0+0x8 | double absTime[5] (I, cpp:9572) |
| +0x39D0+0x30 | float deltaTime[5] (I, cpp:9573) |
| +0x39D0+0x44 | int viewID (I, cpp:9573) |
| +0x39D0+0x48 | m_viewIdStudio (I, cpp:9573) |
| +0x39D0+0xBC0 | m_environmentParms, idStaticParmBlock<640>: values* +0, u16 indices* +0x10, count +0x18 (I, cpp:9574) |
| +0x39D4 | Byte. When set, the static world's localTime uses timescale 3, else 1 (I, cpp:9575,9608). It overlaps renderView_t+0x4 |
| +0x3A66 | u8 noProjRebuild. Nonzero means no per-model P (I, cpp:9565) |
| +0x3A6C | float fov[2] (+0x3A6C, +0x3A70) (I, cpp:9564) |
| +0x3A78 | float cameraPosition[3] (I, cpp:9563) |
| +0x7390 | Projection matrix P, used by 0x340410 for the MVP (C, ED §3; cpp:9560) |
| +0x7450 | View matrix V, used by 0x340410 for MV (C, ED §3; cpp:9559) |
| +0x7510 | View-projection (the constant buffer's VP) (I, cpp:9561) |
| +0x7590 | Previous view-projection (I, cpp:9562) |

## Per-view render object and camera views, from 0x374E40, 0x373950, 0x444C0

| Offset | Field |
|---|---|
| +0xBCFC | u8 m_justTeleported. When set at 0x374E40, current origin/view/proj/VP are copied over the previous ones, and the flag is cleared at 0x37624B. Set by the ctor 0x373950 and by 0x44CD80 (C, CC 2; cpp:14145). **Partial conflict:** ED §6 says the engine has "no reset-prev flag or per-model cut flag". This flag is per view, not per model, and not a general cut flag |
| view +0xA8 | Origin in the view struct copied by 0x444C0 (duplicate at +0xC0) (I, cpp:429-430) |
| view +0xCC | Axis in the copied view struct (I, cpp:431) |

## idGameLocal (pointer at 0x39A5290; vtable 0x1C940A8), from 0x8ACDF0, 0x8A4830

| Offset | Field |
|---|---|
| +0x1E8940 | Game's idRenderWorldLocal* (C, ED §1; RW §1; cpp:9811) |
| +0x1F52B8 | arkRenderViewManager stack (list ptr, count low 24 bits at +8); active view = last entry (C, CC 1) |
| +0x1F6EC8 | arkGameLogicManager (embedded): +0x8 owner, +0x18 state objects, +0x528 stack data, +0x530 stack count (I, cpp:85-89) |
| +0x2E7428 | Game clock (timers, see next section) (I, cpp:66) |
| +0x3130B0 | Managed objects; slot 0 = player entity (I, cpp:14146,14183) |
| +0x341058 | State field set to 4 in 0x8A4830 (I, MP Replacement 2) |
| +0x3415D0 | Think/physics job batches synced with 0x7A9B0/0x7ACA0 (C, ED §4) |
| vtbl slot 28 (+0xE0) | Clock-delta accessor 0x8A8980, returns timer[index] (I, cpp:95-101) |

## Game clock (idGameLocal+0x2E7428; update 0x59990), from 0x59990

| Offset | Field |
|---|---|
| timers | Array of 0x50-byte timers: 0 real, 1 scaled, 2 simulation. Delta at timer+0x28 (I, cpp:95-97) |
| +0x68 | Scaled time, advanced every rendered frame (I, cpp:67; DT game clock) |
| +0x74 | Scaled-timer scale (I, cpp:74) |
| +0xB8 | Simulation time, advanced by n x 1/120 (I, cpp:68; DT game clock) |
| +0xC0 | Simulation-timer scale (I, cpp:75) |
| +0xC8 | Simulation-timer delta (timer 2 delta) (I, cpp:102) |
| +0xE8 | Simulation-timer target scale (I, cpp:76) |
| +0x110 / +0x138 | Timer 3 scale / target scale (I, cpp:77-78) |
| +0x160 / +0x188 | Timer 4 scale / target scale (I, cpp:79-80) |
| +0x198 | Frame tick count (I, cpp:81) |

## Entity (game side), from 0x87C5D0, 0x8780D0

| Offset | Field |
|---|---|
| +0xD0 | bit1 = present pending. GetRenderBounds/Center compute from the entity transform while it is set (C, ED §1/§5) |
| +0xF0 | Render model pointer (C, ED §1) |
| +0x300 | Origin vec3 (C, ED §1; cpp:14148) |
| +0x30C | Axis 3x3 (C, ED §1) |
| +0x330 | Scale vec3 (C, ED §1) |
| vtbl+0x98 | Present, generic 0x87C5D0 (C, ED §1) |

## arkCpntPlayerCamera, from 0x7F43B0

| Offset | Field |
|---|---|
| +0x25200 | m_currentMode (I, CC 5; cpp:14149) |
| +0x25204 | m_targetMode (I, CC 5; cpp:14150) |
| +0x25208 | Mode queue, 8 entries (I, CC 5) |
| +0x25258 | Applied blend (I, CC 5) |

## Particles and FX, from 0x227190, 0x680800

| Offset | Field |
|---|---|
| system +0x8 | Render model (I, cpp:8326) |
| system +0x24 | Flags; 0x40 = screen particle (I, cpp:8327) |
| camera blood +0x10 | FX component (I, cpp:14663) |
| camera blood +0x18 | Decl; m_bloodLightFx at decl+0x298, m_bloodHeavyFx at decl+0x2A0 (I, cpp:14643,14666) |
| camera blood +0x24 | Heavy FX instance id (I, cpp:14665) |

## Draw surface and shadow caster entries, from 0x319560

| Offset | Field |
|---|---|
| drawSurface +0x8 | Render model pointer (C, RW §2/§4) |
| shadow caster entry (stride 0x30) +0x8 | Matrix pointer (GOG-only hook; Steam builders not located) (I, cpp:391-392) |

## Command system (pointer 0x228BAE0; vtable 0x1AEF458), from 0xFEC70

| Offset | Field |
|---|---|
| vtbl+0x48 | AppendText 0xFEC70. "LoadGame <slot>" is run by the main loop 0x45460, handler 0x658D00 (I, cpp:9104-9111) |

## additions

Fields not covered above, for idCVar and idCommonLocal (no fields for the 0x248 load request were found in these sources):

| Offset | Field |
|---|---|
| idCVar +0x28 | Integer value (I, cpp:343) |
| idCVar +0x2C | Float value (I, cpp:344) |
| idCVar +0x30 | Name pointer, checked before writes (I, cpp:345) |
| idCVar +0x78 | Next pointer in the static list (head 0x31C04B0) (I, cpp:14930) |
| idCVar size 0x100 | Object size; built by ctor 0x100840; flags 1 bool, 2 int, 4 float (I, cpp:14931-14934) |
| idCVarSystemLocal vtbl+0xD0 | RegisterStatics 0x1020A0 (object 0x31C0640) (I, cpp:14926-14929) |
| idCommonLocal (static 0x25AF110, vtable 0x1AC4D88) +0x12D8 | Load-prompt callback handle; -1 = no prompt (I, cpp:318) |
| idCommonLocal +0x19A0 | Load flags; bit1 (value 2) lets the loading loop 0x4B190 continue, set by callback 0x47D70 (I, cpp:319,9098) |
| idCommonLocal vtbl+0xB8 | Frame 0x48AD0 (C, ED §4) |
| idRenderSystemLocal (static 0x32FC580) +0xE0 | Worlds idList (I, ED §1) |
