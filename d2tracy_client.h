// d2tracy_client.h - optional Tracy zones for any Dishonored 2 mod, through D2Tracy.asi (no link dependency).
// Copied from re-corpus/tools/d2tracy/d2tracy_client.h; keep in sync.
// If D2Tracy.asi is not loaded (or disabled), every call is a cheap no-op.
//   #include "d2tracy_client.h"
//   void Frame() { D2T_ZONE("RT reflections dispatch"); ... }      // zone for the rest of the scope
//   D2T_PLOT("rt rays (M)", rays / 1e6);                            // value plot on the timeline
//   D2T_MESSAGE("FG enabled");                                      // message marker
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string.h>
namespace d2t {
// Must match D2Tracy's ___tracy_c_zone_context (Tracy 0.15, TRACY_ON_DEMAND):
// 16 bytes, so it is returned through a hidden pointer and passed by pointer.
struct Ctx { uint32_t id; int32_t active; uint64_t connectionId; };
static_assert(sizeof(Ctx) == 16, "D2Tracy is built with TRACY_ON_DEMAND (16-byte zone context)");
struct Api {
   uint64_t (*alloc_srcloc_name)(uint32_t, const char*, size_t, const char*, size_t, const char*, size_t, uint32_t);
   Ctx (*zone_begin_alloc)(uint64_t, int32_t);
   void (*zone_end)(Ctx);
   void (*plot)(const char*, double);
   void (*message)(const char*, size_t, int32_t);
   bool ok;
};
inline Api& api()
{
   static Api a = [] {
      Api r{}; HMODULE m = GetModuleHandleA("Dishonored2Tracy.asi"); if (!m) m = GetModuleHandleA("D2Tracy.asi");
      if (m) {
         r.alloc_srcloc_name = (decltype(r.alloc_srcloc_name))GetProcAddress(m, "___tracy_alloc_srcloc_name");
         r.zone_begin_alloc = (decltype(r.zone_begin_alloc))GetProcAddress(m, "___tracy_emit_zone_begin_alloc");
         r.zone_end = (decltype(r.zone_end))GetProcAddress(m, "___tracy_emit_zone_end");
         r.plot = (decltype(r.plot))GetProcAddress(m, "___tracy_emit_plot");
         r.message = (decltype(r.message))GetProcAddress(m, "___tracy_emit_message");
         r.ok = r.alloc_srcloc_name && r.zone_begin_alloc && r.zone_end;
      }
      return r; }();
   return a;
}
struct Zone {
   Ctx c{}; bool on;
   Zone(const char* name, const char* file, uint32_t line) : on(api().ok)
   { if (on) c = api().zone_begin_alloc(api().alloc_srcloc_name(line, file, strlen(file), name, strlen(name), name, strlen(name), 0), 1); }
   ~Zone() { if (on) api().zone_end(c); }
};
}
#define D2T_CAT2(a, b) a##b
#define D2T_CAT(a, b) D2T_CAT2(a, b)
#define D2T_ZONE(name) ::d2t::Zone D2T_CAT(d2t_zone_, __LINE__)(name, __FILE__, __LINE__)
#define D2T_PLOT(name, value) do { if (::d2t::api().plot) ::d2t::api().plot(name, (double)(value)); } while (0)
#define D2T_MESSAGE(text) do { if (::d2t::api().message) ::d2t::api().message(text, strlen(text), 0); } while (0)
