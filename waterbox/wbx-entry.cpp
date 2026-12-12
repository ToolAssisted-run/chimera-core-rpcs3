// The chimera guest ABI layer: wraps rpcs3-driver into the miniBox core ABI
// (the same export surface as the other chimera cores). Compiled ONLY for
// the guest; run-native.cpp is the native twin.
//
// M1 scope: boot + frame advance + the main-memory domain. Video, audio,
// input, savedata and settings arrive with their milestones.
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>

#include <emulibc.h>
#include <waterbox_settings.h>
#include <waterbox_slots.h>

#include "rpcs3-driver.h"

/* this core's windows in Chimera's Emulator menu: miniBox's ready-made Export
 * Save Data, built on its exports (Chimera has no tool of its own for a core,
 * Chimera issue 610) */
#define WBX_WINDOWS_IMPLEMENTATION
#include <waterbox_windows.h>

static char g_loadError[512];

extern "C" void chimera_rpcs3_install_gpu_bridge(uint64_t addr);
// gl-shim.cpp: the engine told us the machine's memory was replaced, and the
// renderer needs to hear it (chimera issue 126)
extern "C" void chimera_gl_note_state_loaded(void);
extern "C" void chimera_rpcs3_vulkan_note_state_loaded(void);

extern "C" {

ECL_EXPORT const char* GetLoadError(void)
{
  return g_loadError;
}

// The game to boot: the project mounts "slots" ({"game":["name"]}, the file
// itself under that canonical name); a rom opened directly arrives as "rom"
// with its real name in "rom.name" so extension detection still works.
static void find_game(char* out, size_t size)
{
  snprintf(out, size, "%s", "game");
  if (!wbx_slot_first("game", out, size))
  {
    char realName[256] = "";
    FILE* f = fopen("rom.name", "rb");
    if (f)
    {
      size_t n = fread(realName, 1, sizeof realName - 1, f);
      while (n && (realName[n - 1] == '\n' || realName[n - 1] == '\r'))
        n--;
      realName[n] = '\0';
      fclose(f);
    }
    char candidate[300];
    snprintf(candidate, sizeof candidate, "%s%s", realName[0] == '/' ? "" : "/", realName);
    FILE* probe = realName[0] ? fopen(candidate, "rb") : nullptr;
    if (!probe && realName[0])
      probe = fopen(realName, "rb"), snprintf(candidate, sizeof candidate, "%s", realName);
    if (probe)
    {
      fclose(probe);
      snprintf(out, size, "%s", candidate);
    }
  }
}

// What the core suggests for these files before any machine exists (the
// engine's ce_suggest_settings): called INSTEAD of Init, on the same mounts.
ECL_EXPORT const char* SuggestSettings(void)
{
  char romName[256];
  find_game(romName, sizeof romName);
  return chimera_rpcs3_suggest(romName);
}

// What the GPU drew, kept with the machine (the renderer's half is in
// GLGSRender.cpp, "what the GPU drew is kept with the machine"). Two blocks,
// both taken here so that each is at the same place in every state of the
// session: the copies themselves, in ordinary memory a state carries - address
// space only until a page of it is written - and a scratch block in memory no
// state carries, where a surface is read before it is compared with its copy.
extern "C" void chimera_rsx_shadow_setup(void* shadow, uint64_t shadow_size, void* scratch, uint64_t scratch_size);
extern "C" void chimera_rsx_shadow_save(void);
extern "C" void chimera_rsx_shadow_state_loaded(void);

static void shadow_blocks(void)
{
  const uint64_t shadow_size = 1024ull << 20, scratch_size = 32ull << 20;
  void* shadow = mmap(nullptr, shadow_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  void* scratch = alloc_invisible(scratch_size);
  if (shadow == MAP_FAILED || scratch == nullptr)
  {
    fprintf(stderr, "chimera: no room for the copies of what the GPU drew; a load will lose them\n");
    return;
  }
  chimera_rsx_shadow_setup(shadow, shadow_size, scratch, scratch_size);
}

ECL_EXPORT int Init(void)
{
  g_loadError[0] = '\0';
  shadow_blocks();

  char romName[256];
  find_game(romName, sizeof romName);

  // the firmware channel mounts the PUP under its declared id
  const char* firmware = nullptr;
  FILE* fw = fopen("PS3UPDAT.PUP", "rb");
  if (fw)
  {
    fclose(fw);
    firmware = "PS3UPDAT.PUP";
  }
  // the disc key slot ({"dkey":["name"]}), optional
  char dkeyName[256] = "";
  const char* dkey = wbx_slot_first("dkey", dkeyName, sizeof dkeyName) ? dkeyName : nullptr;
  if (!dkey)
  {
    FILE* dk = fopen("dkey", "rb");
    if (dk)
    {
      fclose(dk);
      dkey = "dkey";
    }
  }
  // the saves to start from: the savedata slot ({"savedata":["name"]}), optional
  char savedataName[256] = "";
  chimera_rpcs3_set_savedata(wbx_slot_first("savedata", savedataName, sizeof savedataName) ? savedataName : nullptr);
  // the packages to install first: the pkg slot ({"pkg":["name", ...]}), any number
  {
    const int packages = wbx_slot_count("pkg");
    for (int i = 0; i < packages; i++)
    {
      char pkgName[256] = "";
      if (wbx_slot_name("pkg", i, pkgName, sizeof pkgName))
        chimera_rpcs3_add_package(pkgName);
    }
  }
  // the licences for what they unlock: the rap slot ({"rap":["name", ...]}),
  // any number. The NAME is the content id, and it is what rpcs3 looks a
  // licence up by, so it travels into the console's exdata unchanged.
  {
    const int raps = wbx_slot_count("rap");
    for (int i = 0; i < raps; i++)
    {
      char rapName[256] = "";
      if (wbx_slot_name("rap", i, rapName, sizeof rapName))
        chimera_rpcs3_add_rap(rapName);
    }
  }
  // which renderer the project asked for; "opengl-hw" only draws when the
  // host also handed over a GPU bridge (SetGpuBridge, before Init)
  char renderer[32] = "null";
  wbx_setting_str("renderer", renderer, sizeof renderer);
  chimera_rpcs3_set_renderer(renderer);
  if (const char* refusal = chimera_rpcs3_renderer_refusal())
  {
    snprintf(g_loadError, sizeof g_loadError, "%s", refusal);
    return 0;
  }
  char spuDecoder[16] = "asmjit";
  wbx_setting_str("spu_decoder", spuDecoder, sizeof spuDecoder);
  chimera_rpcs3_set_spu_decoder(spuDecoder);
  char ppuDecoder[16] = "interpreter";
  wbx_setting_str("ppu_decoder", ppuDecoder, sizeof ppuDecoder);
  // The recompiler compiles for x86-64-v3 (AVX2 and its companions), one
  // target for every machine so the code is the same everywhere. A processor
  // without it would die on the first compiled instruction; it is told so
  // instead, now that LLVM is the default (chimera#316).
  if (strcmp(ppuDecoder, "llvm") == 0 && !__builtin_cpu_supports("x86-64-v3"))
  {
    snprintf(g_loadError, sizeof g_loadError, "error.no_avx2");
    return 0;
  }
  chimera_rpcs3_set_ppu_decoder(ppuDecoder);
  // whether finished render targets are written back into the console's
  // memory, where a game that reads its own picture expects them
  chimera_rpcs3_set_write_color_buffers(wbx_setting_bool("writeColorBuffers", 0));
  chimera_rpcs3_set_read_color_buffers(wbx_setting_bool("readColorBuffers", 0));
  // the rest of rpcs3's own configuration a project can choose (what the
  // RPCS3 wiki recommends per game): each as the settings channel spells it,
  // for the driver to hand to rpcs3's own parser
  for (int i = 0; const char* name = chimera_rpcs3_option_name(i); i++)
  {
    char value[256];
    if (wbx_setting_str(name, value, sizeof value) >= 0)
      chimera_rpcs3_set_option(name, value);
  }
  // which controller ports have a pad in them (port1..port7): before the pad
  // handler binds, which is at boot, and before the frontend asks which
  // controls exist, which is after Init
  for (int port = 0; port < 7; port++)
  {
    char key[8];
    snprintf(key, sizeof key, "port%d", port + 1);
    char device[16] = "none";
    if (port == 0)
      strcpy(device, "dualshock3");
    wbx_setting_str(key, device, sizeof device);
    chimera_rpcs3_set_port(port, strcmp(device, "none") != 0);
  }

  // A disc is a retail game, and a retail game links against the system
  // software: without the firmware it boots into nothing, a machine that runs
  // and never polls or draws. Refusing here names the cause; the firmware
  // declaration stays optional because homebrew ELFs boot without it.
  if (!firmware)
  {
    const size_t n = strlen(romName);
    if (n >= 4 && (strcmp(romName + n - 4, ".iso") == 0 || strcmp(romName + n - 4, ".ISO") == 0))
    {
      snprintf(g_loadError, sizeof g_loadError,
               "error.needs_firmware");
      return 0;
    }
  }
  if (!chimera_rpcs3_init(nullptr, romName, firmware, dkey))
  {
    snprintf(g_loadError, sizeof g_loadError, "%s", chimera_rpcs3_error());
    return 0;
  }
  return 1;
}

// The GPU bridge: the host's dispatcher, handed over before Init when the
// frontend has a real GL context to offer (see waterbox/gl-shim.cpp)
ECL_EXPORT void SetGpuBridge(uint64_t addr)
{
  chimera_rpcs3_install_gpu_bridge(addr);
}

// The Vulkan bridge: the same, for a frontend that has a Vulkan device to
// offer (see waterbox/vk-shim.cpp). Chimera hands a core both bridges when it
// exports both, and the Renderer setting picks.
extern "C" void chimera_rpcs3_install_vulkan_bridge(uint64_t addr);
ECL_EXPORT void SetVulkanBridge(uint64_t addr)
{
  chimera_rpcs3_install_vulkan_bridge(addr);
}

// miniBox calls this on the faulting thread when a guest instruction hits a
// page this guest protected; nonzero means retry the access
ECL_EXPORT int GuestFaultHandler(uint64_t addr, uint64_t is_write)
{
  return chimera_rpcs3_on_fault(addr, is_write != 0);
}

// how many guest faults the renderer handled so far (diagnostic)
ECL_EXPORT uint64_t GetFaultCount(void)
{
  return chimera_rpcs3_fault_count();
}

// frames the RSX ended and flips it showed (diagnostic; the gate's rsx:held-flip)
ECL_EXPORT uint64_t GetFrameEndCount(void)
{
  return chimera_rpcs3_frame_ends();
}

ECL_EXPORT uint64_t GetFlipCount(void)
{
  return chimera_rpcs3_flips();
}

// how many faults of the RSX's own were served by opening the page (diagnostic)
ECL_EXPORT uint64_t GetWindowCount(void)
{
  return chimera_rpcs3_window_count();
}

// The windows without a renderer (rpcs3-driver.h): diagnostic. Nothing but a
// gate leg calls it.
ECL_EXPORT int64_t WindowProbe(uint32_t pages)
{
  return chimera_rpcs3_window_probe(pages);
}

// what the memory filesystem holds and how much of it the disc is standing in
// for (diagnostic, never machine state; rpcs3-driver.h names the indices)
ECL_EXPORT uint64_t GetMemfsStat(int32_t which)
{
  return chimera_rpcs3_memfs_stat(which);
}

// A game's data install in miniature (rpcs3-driver.h): diagnostic. Which file
// to copy arrives as a mounted file called "disccopy", because a sandboxed
// guest is handed no arguments and no environment of its own; its first line
// is the path on the disc; a second line carries "raw" for the control and
// "verify" to read back without copying. Nothing but a gate leg mounts it.
ECL_EXPORT int64_t DiscCopyProbe(void)
{
  char spec[512] = "";
  FILE* f = fopen("disccopy", "rb");
  if (!f)
    return -100;
  const size_t n = fread(spec, 1, sizeof spec - 1, f);
  fclose(f);
  spec[n] = '\0';
  char* nl = strchr(spec, '\n');
  int flags = 0;
  if (nl)
  {
    *nl = '\0';
    if (strstr(nl + 1, "raw"))
      flags |= 1;
    if (strstr(nl + 1, "verify"))
      flags |= 2;
  }
  return chimera_rpcs3_disc_copy_probe(spec, flags);
}

// A file on the console's disk read back through the machine's own file
// system (rpcs3-driver.h): diagnostic. The console paths arrive as a mounted
// file called "hddprobe", one a line, because a sandboxed guest is handed no
// arguments; `index` picks the line. Returns the size (-1: no such file,
// -100: no list, -101: no such line) and keeps the bytes' hash for
// HddFileProbeHash. Nothing but a test mounts it.
static uint64_t g_hdd_probe_hash = 0;
ECL_EXPORT int64_t HddFileProbe(int32_t index)
{
  g_hdd_probe_hash = 0;
  FILE* f = fopen("hddprobe", "rb");
  if (!f)
    return -100;
  char line[512];
  int32_t at = 0;
  int64_t result = -101;
  while (fgets(line, sizeof line, f))
  {
    if (at++ != index)
      continue;
    line[strcspn(line, "\r\n")] = '\0';
    result = chimera_rpcs3_hdd_file_probe(line, &g_hdd_probe_hash);
    break;
  }
  fclose(f);
  return result;
}

ECL_EXPORT uint64_t HddFileProbeHash(void)
{
  return g_hdd_probe_hash;
}

// Diagnosis, never machine state: every CPU thread, where it is and what it
// last called, to the host's stderr. For a machine that has gone quiet - a
// PPU parked in an lv2 wait names the HLE function it is parked in.
ECL_EXPORT void DebugThreads(void)
{
  chimera_rpcs3_debug_threads();
}

// The compile cache bridge: the host's dispatcher, handed over before Init
// when the frontend keeps compiled objects for this core (cache-bridge.h)
ECL_EXPORT void SetCacheBridge(uint64_t addr)
{
  chimera_rpcs3_install_cache_bridge(addr);
}

ECL_EXPORT uint64_t GetCacheFetched(void)
{
  return chimera_rpcs3_cache_fetched();
}

ECL_EXPORT uint64_t GetCacheStored(void)
{
  return chimera_rpcs3_cache_stored();
}

// A precompile session: set before Init; the host then pumps FrameAdvance
// until IsPrecompileDone, reading GetPrecompileDone/Total for its bar
ECL_EXPORT void SetPrecompile(int32_t index, int32_t count, int32_t firmware_too)
{
  chimera_rpcs3_set_precompile(index, count, firmware_too);
}

ECL_EXPORT int IsPrecompileDone(void)
{
  return chimera_rpcs3_precompile_done();
}

static uint32_t g_pre_done, g_pre_total;

ECL_EXPORT uint32_t GetPrecompileDone(void)
{
  chimera_rpcs3_precompile_progress(&g_pre_done, &g_pre_total);
  return g_pre_done;
}

ECL_EXPORT uint32_t GetPrecompileTotal(void)
{
  chimera_rpcs3_precompile_progress(&g_pre_done, &g_pre_total);
  return g_pre_total;
}

ECL_EXPORT int IsGpuActive(void)
{
  return chimera_rpcs3_gpu_active();
}

// Told after every load of the machine - a savestate, a branch file, a
// greenzone restore - with the machine stopped and before it runs again. The
// engine calls it AFTER the memory has been replaced, which is what makes the
// flag it sets survive the load (gl-shim.cpp, chimera issue 126).
//
// The only thing this core keeps that a load invalidates is the renderer's
// claim about which GL context its objects came from. Everything else it
// derives from memory it derives again.
ECL_EXPORT void StateLoaded(void)
{
  chimera_gl_note_state_loaded();
  chimera_rpcs3_vulkan_note_state_loaded();
  // whether the state that has just been loaded brought the render targets'
  // pixels with it, said before a frame can say otherwise
  chimera_rsx_shadow_state_loaded();
}

// Told before every state the engine takes of the machine - a greenzone
// capture, a savestate, a branch's state file - with the machine stopped
// between frames. The render targets live in the driver and nowhere in the
// machine's memory, so this is when their pixels are copied to where a state
// can carry them; after a load the renderer gives them back to the surfaces it
// kept (chimera issue 190). It writes only that block: not a byte the game can
// read, so whether a state is taken is nothing the machine can tell.
ECL_EXPORT void StateSaving(void)
{
  chimera_rsx_shadow_save();
}

ECL_EXPORT void FrameAdvance(uint64_t /*input*/)
{
  chimera_rpcs3_frame();
}

// 7 ports x 17 buttons, 7 ports x 4 axes, in the driver's wire order
ECL_EXPORT int IsButtonActive(int32_t index)
{
  return index >= 0 && index < 7 * 17 && chimera_rpcs3_port_present(index / 17);
}

ECL_EXPORT int IsAxisActive(int32_t index)
{
  return index >= 0 && index < 7 * 4 && chimera_rpcs3_port_present(index / 4);
}

ECL_EXPORT void SetButton(int32_t index, int32_t state)
{
  chimera_rpcs3_set_button(index / 17, index % 17, state);
}

ECL_EXPORT void SetAxis(int32_t index, int32_t value)
{
  // the frontend's signed axis (-128..127) onto the pad's byte
  chimera_rpcs3_set_axis(index / 4, index % 4, value + 128);
}

ECL_EXPORT int InputWasRead(void)
{
  return chimera_rpcs3_input_was_read();
}

// The picture's size, in no savestate (ECL_INVISIBLE) with the picture it
// describes: written only when Chimera asks for the picture, which a Turbo seek
// does not, so a size that changed during the seek left a state stored after it
// other bytes than one stored after the same frames drawn (Chimera's turbo
// states check). The driver works it out again whenever it is asked.
ECL_INVISIBLE static int g_vw, g_vh;
static int g_an;

ECL_EXPORT uint32_t* GetVideoBgra(void)
{
  return const_cast<uint32_t*>(chimera_rpcs3_video(&g_vw, &g_vh));
}

ECL_EXPORT int GetVideoWidth(void)
{
  chimera_rpcs3_video(&g_vw, &g_vh);
  return g_vw;
}

ECL_EXPORT int GetVideoHeight(void)
{
  chimera_rpcs3_video(&g_vw, &g_vh);
  return g_vh;
}

ECL_EXPORT int16_t* GetAudio(void)
{
  return const_cast<int16_t*>(chimera_rpcs3_audio(&g_an));
}

ECL_EXPORT int GetAudioSampleCount(void)
{
  chimera_rpcs3_audio(&g_an);
  return g_an;
}

ECL_EXPORT int GetVsyncNumerator(void)
{
  return chimera_rpcs3_vsync_numerator();
}

ECL_EXPORT int GetVsyncDenominator(void)
{
  return chimera_rpcs3_vsync_denominator();
}

// The PS3's main memory block: 0x00010000 for 0x0FFF0000 bytes, mapped whole
// at init and never unmapped, so the frontend reads the guest view directly.
ECL_EXPORT int GetMemoryDomainCount(void)
{
  return 1;
}

ECL_EXPORT const char* GetMemoryDomainName(int)
{
  return "MainRAM";
}

ECL_EXPORT uint8_t* GetMemoryDomainPtr(int)
{
  return chimera_rpcs3_main_memory_ptr();
}

ECL_EXPORT int64_t GetMemoryDomainSize(int)
{
  return 0x0FFF0000;
}

ECL_EXPORT int GetMemoryDomainWritable(int)
{
  return 1;
}

ECL_EXPORT uint64_t GetMainMemoryDigest(void)
{
  return chimera_rpcs3_main_memory_digest();
}

static int64_t g_tty_n;

ECL_EXPORT const uint8_t* GetTty(void)
{
  return chimera_rpcs3_tty(&g_tty_n);
}

ECL_EXPORT int64_t GetTtySize(void)
{
  chimera_rpcs3_tty(&g_tty_n);
  return g_tty_n;
}

ECL_EXPORT int GetThreadCount(void)
{
  return chimera_rpcs3_thread_count();
}

ECL_EXPORT uint64_t GetMachineTimeNs(void)
{
  return chimera_rpcs3_machine_time_ns();
}

// ---- save data export (chimera docs/save-data.md) ---------------------------
ECL_EXPORT int32_t GetSaveDataFileCount(void)
{
  return chimera_rpcs3_savedata_count();
}

ECL_EXPORT const char* GetSaveDataFileName(int32_t index)
{
  return chimera_rpcs3_savedata_name(index);
}

ECL_EXPORT int64_t GetSaveDataFileSize(int32_t index)
{
  return chimera_rpcs3_savedata_size(index);
}

ECL_EXPORT const uint8_t* GetSaveDataFileBuffer(int32_t index)
{
  return chimera_rpcs3_savedata_data(index);
}

ECL_EXPORT int IsRunning(void)
{
  return chimera_rpcs3_is_running();
}

}  // extern "C"
