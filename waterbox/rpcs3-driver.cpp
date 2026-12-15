// The adapter between the RPCS3 emulator library and the Chimera core
// surface: fills the emulator's callback table with headless answers, pins
// the configuration to the deterministic machine, boots, and drives one
// vblank period of virtual time per frame through vsched.
// SPDX-License-Identifier: MIT

#include "stdafx.h"

#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/vfs_config.h"
#include "Emu/IdManager.h"
#include "Emu/VFS.h"
#include "Emu/Memory/vm.h"
#include "Utilities/JIT.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/PPUDisAsm.h"
#include "Emu/Cell/SPUDisAsm.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/RSX/Null/NullGSRender.h"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/Audio/AudioBackend.h"
#include "Emu/Audio/Null/NullAudioBackend.h"
#ifdef CHIMERA_GL_BRIDGE
#include "Emu/RSX/GL/GLGSRender.h"
#endif
#ifdef CHIMERA_VK_BRIDGE
#include "Emu/RSX/VK/VKGSRender.h"
#endif
#include "util/video_provider.h"
#include "Emu/CPU/CPUThread.h"
#include "Emu/Memory/vm_locking.h"
#include "Emu/system_progress.hpp"
#include "Emu/VFS.h"
#include "Utilities/Thread.h"
extern atomic_t<recording_mode> g_recording_mode;
u32 g_chimera_precompile_index = 0, g_chimera_precompile_count = 0, g_chimera_precompile_done = 0, g_chimera_precompile_total = 0;
// the sweep gives each session different files; inside one, its parts are all its own
u32 g_chimera_precompile_in_sweep = 0;
void chimera_ppu_precompile(std::vector<std::string>& dir_queue);
extern void ppu_initialize();
namespace rsx { extern std::function<bool(u32 addr, bool is_writing)> g_access_violation_handler; }
#include "Emu/Audio/Null/null_enumerator.h"
#include "Emu/Io/Null/NullKeyboardHandler.h"
#include "Emu/Io/Null/NullMouseHandler.h"
#include "Emu/Io/Null/null_camera_handler.h"
#include "Emu/Io/Null/null_music_handler.h"
#include "Emu/Io/KeyboardHandler.h"
#include "Emu/Io/MouseHandler.h"
#include "Emu/Cell/Modules/cellMsgDialog.h"
#include "Emu/Cell/Modules/cellOskDialog.h"
#include "Emu/Cell/Modules/cellSaveData.h"
#include "Emu/Cell/Modules/cellSysutil.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/overlay_save_dialog.h"
#include "Emu/Cell/Modules/sceNpTrophy.h"
#include "Input/pad_thread.h"
#include "Emu/Io/PadHandler.h"
#include "Emu/Io/pad_types.h"
#include "Emu/Cell/Modules/cellPad.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/rsx_utils.h"
#include "Loader/PUP.h"
#include "Loader/ISO.h"
#include "Crypto/unpkg.h"
#include "Loader/TAR.h"
#include "Crypto/unself.h"
#include "Crypto/key_vault.h"
#include "util/sysinfo.hpp"
#include "Utilities/File.h"
#include "Utilities/Thread.h"
#include "util/video_source.h"
#include "util/logs.hpp"

#include <algorithm>
#include <deque>
#include <string>
#include <mutex>
#include <unordered_set>

#include <cctype>
#include <cstring>
#include <sys/stat.h>
#include <memory>

#include "archive.h"
#include "sevenzip.h"
#include "memfs.h"
#include "rpcs3-driver.h"
#include "wiki-compat.h"
#include <unistd.h>
#include "chimera-assets.h"
#include "cache-bridge.h"
#include "vsched.h"

/* A text a person reads is a key of languages/en.json, each of its
 * arguments after a TEXT_ARG; a reason put inside another text separates its
 * own with TEXT_INNER, and a text of several puts a TEXT_LINE before each
 * (chimera docs/translations.md). Each is a string of its own so the byte
 * after it is never read as more of its hex. */
#define TEXT_ARG "\x1f"
#define TEXT_INNER "\x1e"
#define TEXT_LINE "\x1d"

// the directory roots the emulator library reads (patch 0003 routes
// fs::get_config_dir/get_cache_dir to these, the Android way)
extern std::string g_android_executable_dir;
extern std::string g_android_config_dir;
extern std::string g_android_cache_dir;
extern fs::file g_tty;

LOG_CHANNEL(chimera_log, "CHIMERA");

namespace
{
  std::string g_error;
  std::string g_work;
  std::string g_tty_path;
  std::vector<u8> g_tty_bytes;
  u64 g_tty_read = 0;
  u64 g_frame_index = 0;
  u64 g_frame_base_ns = 0;
  bool g_booted = false;
  std::string g_firmware_version;

  // "call from main thread": the driver thread is vsched thread 0 and runs
  // this queue whenever it holds the machine.
  struct main_task
  {
    std::function<void()> func;
    atomic_t<u32>* wake_up;
  };
  std::deque<main_task> g_main_queue;
  atomic_t<u32> g_main_word{0};

  void run_main_queue()
  {
    while (!g_main_queue.empty())
    {
      main_task t = std::move(g_main_queue.front());
      g_main_queue.pop_front();
      t.func();
      if (t.wake_up)
      {
        *t.wake_up = 1;
        t.wake_up->notify_one();
      }
    }
  }

  void fail(const std::string& what)
  {
    g_error = what;
    chimera_log.error("%s", what);
  }

  // A boot that was refused leaves the emulator's object manager (g_fxo)
  // populated: Emulator::Load creates every object before it decrypts the
  // executable, and a Load that returns an error destroys none of them.
  // Nothing else does either - Emulator::Kill returns at once on a machine
  // that is already stopped - so the objects live until the process exits,
  // where the typemap's own destructor ensure()s they are gone and aborts.
  // That is how the native reference died with SIGABRT AFTER printing the
  // licence refusal (chimera#123): the sentence was right and the exit code
  // was 134. In the sandbox the box is dropped without running destructors,
  // so it never showed there. Taken down here, once, on every refusal after
  // the emulator was asked to boot.
  void discard_refused_machine()
  {
    if (!Emu.IsStopped())
    {
      Emu.Kill(false);
      const u64 deadline = vsched_now_ns() + 30ull * 1000000000ull;
      while (!Emu.IsStopped(true) && vsched_now_ns() < deadline)
      {
        run_main_queue();
        vsched_yield_default();
      }
      run_main_queue();
    }
    Emu.CleanUp();
  }

  // ---- the frame's input, output and the machine's view of them ----------
  constexpr int PORTS = 7;
  constexpr int BUTTONS = 17;  // Up Down Left Right Select Start L3 R3 Triangle Circle Cross Square L1 R1 L2 R2 PS
  constexpr int AXES = 4;      // LX LY RX RY
  bool g_port_present[PORTS] = {true, false, false, false, false, false, false};
  bool g_button[PORTS][BUTTONS];
  u8 g_axis[PORTS][AXES] = {{128, 128, 128, 128}, {128, 128, 128, 128}, {128, 128, 128, 128}, {128, 128, 128, 128}, {128, 128, 128, 128}, {128, 128, 128, 128}, {128, 128, 128, 128}};
  bool g_input_read = false;

  // the wire order above as the pad's (offset, keycode) pairs
  const std::pair<u32, u32> g_button_codes[BUTTONS] = {
      {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_UP},       {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_DOWN},
      {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_LEFT},     {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_RIGHT},
      {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_SELECT},   {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_START},
      {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_L3},       {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_R3},
      {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_TRIANGLE}, {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_CIRCLE},
      {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_CROSS},    {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_SQUARE},
      {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_L1},       {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_R1},
      {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_L2},       {CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_R2},
      {CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_PS},
  };
  const u32 g_axis_offsets[AXES] = {CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X, CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y, CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X, CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y};

  // The core's pad handler: a DualShock 3 per present port whose state is
  // whatever the frame set. rpcs3's pad thread calls process() every
  // pad_sleep of machine time; cellPadGetData reads the external lists.
  class chimera_pad_handler final : public PadHandlerBase
  {
  public:
    chimera_pad_handler() : PadHandlerBase(pad_handler::null)
    {
      b_has_pressure_intensity_button = false;
    }
    void init_config(cfg_pad* cfg) override
    {
      if (cfg)
        cfg->from_default();
    }
    std::vector<pad_list_entry> list_devices() override
    {
      return {pad_list_entry("Chimera Pad", false)};
    }
    bool bindPadToDevice(std::shared_ptr<Pad> pad) override
    {
      const u32 port = pad->m_player_id;
      if (port >= PORTS || !g_port_present[port])
        return false;
      pad->m_port_status = CELL_PAD_STATUS_CONNECTED | CELL_PAD_STATUS_ASSIGN_CHANGES;
      pad->m_device_capability = CELL_PAD_CAPABILITY_PS3_CONFORMITY | CELL_PAD_CAPABILITY_PRESS_MODE | CELL_PAD_CAPABILITY_HP_ANALOG_STICK | CELL_PAD_CAPABILITY_ACTUATOR | CELL_PAD_CAPABILITY_SENSOR_MODE;
      pad->m_device_type = CELL_PAD_DEV_TYPE_STANDARD;
      pad->m_class_type = CELL_PAD_PCLASS_TYPE_STANDARD;
      pad->m_class_profile = 0;
      // the pad thread mirrors these into the external lists cellPad reads
      pad->m_buttons.clear();
      for (int b = 0; b < BUTTONS; b++)
        pad->m_buttons.emplace_back(g_button_codes[b].first, std::vector<std::set<u32>>{}, g_button_codes[b].second);
      for (int a = 0; a < AXES; a++)
        pad->m_sticks[a] = AnalogStick(g_axis_offsets[a], {}, {});
      m_pads[port] = pad;
      return true;
    }
    void process() override
    {
      connected_devices = 0;
      for (int port = 0; port < PORTS; port++)
      {
        auto& pad = m_pads[port];
        if (!pad)
          continue;
        connected_devices++;
        for (int b = 0; b < BUTTONS; b++)
        {
          pad->m_buttons[b].m_pressed = g_button[port][b];
          pad->m_buttons[b].m_value = g_button[port][b] ? 255 : 0;
        }
        for (int a = 0; a < AXES; a++)
          pad->m_sticks[a].m_value = g_axis[port][a];
      }
    }

  private:
    std::shared_ptr<Pad> m_pads[PORTS];
  };

  // ---- audio: mixed blocks by machine time -------------------------------
  std::vector<s16> g_audio_ring;  // interleaved stereo
  std::vector<s16> g_audio_frame;
  u64 g_audio_residue = 0;

  // ---- video: the display buffer at flip ----------------------------------
  std::vector<u32> g_video;
  int g_video_w = 0, g_video_h = 0;

  // the renderer: what the project asked for, and whether a GPU answers
  bool s_renderer_opengl = false;
  bool s_renderer_vulkan = false;
  bool s_gpu = false;
  // drawing with the Vulkan renderer (then s_gpu is true as well)
  bool s_vulkan = false;
  bool s_write_color_buffers = false;
  bool s_read_color_buffers = false;
  char s_spu_decoder[16] = "asmjit";
  // the project's settings that are rpcs3's own configuration, by the name
  // the project gives them (chimera_rpcs3_set_option), applied after the pins
  std::vector<std::pair<std::string, std::string>> s_options;
  char s_ppu_decoder[16] = "interpreter";
  // a precompile session: boot, compile every Nth module of the sweep, stop
  int s_precompile_index = 0, s_precompile_count = 0;
  bool s_precompile_firmware = true;
  std::atomic<bool> s_precompile_done{false};
  // one of the emulator's own threads: those go through the scheduler
  std::unique_ptr<named_thread<std::function<void()>>> s_precompile_thread;
  extern "C" int chimera_rpcs3_gpu_bridge_present(void) __attribute__((weak));
  // the Vulkan bridge exists in the sandboxed core only (waterbox/vk-shim.cpp)
  extern "C" int chimera_rpcs3_vulkan_bridge_present(void) __attribute__((weak));
  extern "C" const char* chimera_rpcs3_vulkan_describe(void) __attribute__((weak));
  // the native reference's renderer calls the driver directly and must bind
  // the host context on its own thread; the guest resolves this to null (the
  // host dispatcher binds for it)
  extern "C" int chimera_gl_host_bind_current(void) __attribute__((weak));

  // The window the RSX backend presents to: there is none. The null backend
  // never draws, and the bridged GL backend arrives with its milestone.
  class headless_frame final : public GSFrameBase
  {
  public:
    void close() override {}
    void reset() override {}
    bool shown() override { return true; }
    void hide() override {}
    void show() override {}
    void toggle_fullscreen() override {}
    void delete_context(draw_context_t) override {}
    draw_context_t make_context() override { return nullptr; }
    void set_current(draw_context_t) override
    {
      if (s_gpu && chimera_gl_host_bind_current)
        chimera_gl_host_bind_current();
    }
    // A flip: the machine's current display buffer (in guest VRAM) becomes
    // the picture. With the null backend that buffer holds whatever the
    // program wrote; the bridged GL backend fills it later.
    void flip(draw_context_t, bool) override
    {
      // the GL renderer hands its picture over through present_frame just
      // before this; nothing to fetch from VRAM
      if (s_gpu)
        return;
      auto* r = rsx::get_current_renderer();
      if (!r)
        return;
      const auto& db = r->display_buffers[r->current_display_buffer];
      if (!db.valid())
        return;
      const u32 w = db.width, h = db.height, pitch = db.pitch ? +db.pitch : w * 4;
      if (w > 4096 || h > 4096)
        return;
      const u32 addr = rsx::get_address(db.offset, CELL_GCM_LOCATION_LOCAL);
      g_video.assign(static_cast<size_t>(w) * h, 0);
      for (u32 y = 0; y < h; y++)
      {
        const u32 row = addr + y * pitch;
        if (!vm::check_addr(row, vm::page_readable, w * 4))
          continue;
        const be_t<u32>* src = vm::_ptr<be_t<u32>>(row);
        for (u32 x = 0; x < w; x++)
          // X8R8G8B8 big-endian word == BGRA little-endian; the X byte is
          // whatever the program left there, and the picture is opaque
          g_video[static_cast<size_t>(y) * w + x] = src[x] | 0xff000000u;
      }
      g_video_w = static_cast<int>(w);
      g_video_h = static_cast<int>(h);
    }
    int client_width() override { return 1280; }
    int client_height() override { return 720; }
    f64 client_display_rate() override { return 60.0; }
    bool has_alpha() override { return false; }
    // the handle type is a variant of window-system handles and headless has
    // none. The null and GL backends never ask; the Vulkan one does, to make
    // its swapchain, and is handed the empty handle (its swapchain here draws
    // to images of its own: vkutils/swapchain_unix.hpp, swapchain_CHIMERA)
#ifdef CHIMERA_VK_BRIDGE
    display_handle_t handle() const override { return display_handle_t{}; }
#else
    display_handle_t handle() const override { fmt::throw_exception("chimera: no display handle"); }
#endif
    // The GL renderer reads its flipped image back for a frame consumer (the
    // path RPCS3 records video through): with the bridge that consumer is
    // the frontend, and the image is the machine's picture for this frame.
    bool can_consume_frame() const override { return s_gpu; }
    void present_frame(std::vector<u8>&& data, u32 pitch, u32 width, u32 height, bool is_bgra) const override
    {
      if (!width || !height || width > 4096 || height > 4096 || data.size() < static_cast<size_t>(pitch) * height)
        return;
      g_video.assign(static_cast<size_t>(width) * height, 0);
      for (u32 y = 0; y < height; y++)
      {
        const u8* row = data.data() + static_cast<size_t>(y) * pitch;
        u32* dst = g_video.data() + static_cast<size_t>(y) * width;
        for (u32 x = 0; x < width; x++)
        {
          const u8* px = row + x * 4;
          // the frontend wants BGRA little-endian words
          dst[x] = is_bgra ? (u32{px[0]} | u32{px[1]} << 8 | u32{px[2]} << 16 | 0xff000000u)
                           : (u32{px[2]} | u32{px[1]} << 8 | u32{px[0]} << 16 | 0xff000000u);
        }
      }
      g_video_w = static_cast<int>(width);
      g_video_h = static_cast<int>(height);
    }
    void take_screenshot(std::vector<u8>&&, u32, u32, bool) override {}
    void update_title(double) override {}
  };

  // The PS3's own "choose a save" list (cellSaveDataListSave/ListLoad and
  // friends). rpcs3 asks the FRONTEND for it, and a frontend that has none is
  // answered as "the user cancelled" - silently, because a cancel is not an
  // error. A game that saves through the list then never saves, and one that
  // does not expect a cancel there waits for ever on a save that was never
  // started: Oblivion stopped on its sepia pause screen (chimera issue 86).
  //
  // The list rpcs3 draws itself is the native overlay, which is all the Qt
  // frontend uses too when it is enabled - so this is that branch and nothing
  // else. It is drawn by the renderer and driven by the PAD, which is the
  // movie's input: the machine sees a person choosing a slot, every time the
  // same. With no overlay manager (the null renderer) there is nothing to show
  // the list on, and the answer stays a cancel - said out loud this time.
  struct overlay_save_dialog final : SaveDialogBase
  {
    s32 ShowSaveDataList(const std::string& base_dir, std::vector<SaveDataEntry>& save_entries, s32 focused, u32 op, vm::ptr<CellSaveDataListSet> listSet, bool enable_overlay) override
    {
      const bool use_end = sysutil_send_system_cmd(CELL_SYSUTIL_DRAWING_BEGIN, 0) >= 0;
      s32 result = -2;
      if (auto manager = g_fxo->try_get<rsx::overlays::display_manager>())
      {
        result = manager->create<rsx::overlays::save_dialog>()->show(base_dir, save_entries, focused, op, listSet, enable_overlay);
        if (result == rsx::overlays::user_interface::selection_code::error)
        {
          fprintf(stderr, "[chimera] the save list could not be shown; the game is told it was cancelled\n");
          result = -2;
        }
      }
      else
      {
        fprintf(stderr, "[chimera] a game asked for the save list and this renderer draws no overlays; it is told the list was cancelled\n");
      }
      if (use_end)
        sysutil_send_system_cmd(CELL_SYSUTIL_DRAWING_END, 0);
      return result;
    }
  };

  // One message, with its argument where the "%0" is - which is all the
  // arguments rpcs3 ever passes through this callback.
  std::string localized_text(localized_string_id id, const char* args)
  {
    const size_t index = static_cast<size_t>(id);
    std::string text = index < chimera_localized_text_count ? chimera_localized_text[index] : "";
    const std::string arg = args ? args : "";
    for (size_t at = text.find("%0"); at != std::string::npos; at = text.find("%0", at + arg.size()))
      text.replace(at, 2, arg);
    return text;
  }

  // Why a package would not install, in a sentence: a boot result on its own
  // says only "Game install failed".
  std::string g_install_error;

  // the disc image in the memory filesystem, when the game is one: the copy
  // probe reaches for it to say how the image should be read
  std::string g_disc_image_rel;

  // Whether this disc image's DATA never decrypted. A Redump image is a PS3
  // disc with its filesystem in the clear and its data regions encrypted, and
  // the key is a separate file (the Disc key slot); handed over without one,
  // the disc reads as a disc whose executable is not an executable, and the
  // boot result for that is the unhelpful "Invalid file or folder". Every
  // bootable PS3 disc begins its EBOOT.BIN with an SCE header, so anything
  // else there is an image whose data is still locked.
  bool iso_data_is_locked(const std::string& iso_path)
  {
    iso_archive arc(iso_path);
    const char* eboot = "PS3_GAME/USRDIR/EBOOT.BIN";  // relative: iso_archive walks from the disc root
    if (!arc.is_valid() || !arc.is_file(eboot))
      return false;
    std::unique_ptr<fs::file_base> f = arc.open(eboot);
    u8 magic[4] = {};
    if (!f || f->read_at(0, magic, sizeof magic) != sizeof magic)
      return false;
    return std::memcmp(magic, "SCE\0", 4) != 0 && std::memcmp(magic, "\177ELF", 4) != 0;
  }

  // Reads a list of packages the emulator can already open and installs them
  // onto the console's hard disk, in one thread and in order: the sandbox's
  // threads are cooperative, and an installation is a sequence, not a race.
  // Two lists reach it - the project's own .pkg files, grafted into the memory
  // filesystem (install_packages, below), and the ones a disc carries for the
  // console to install before it runs (INSDIR, PKGDIR, PS3_EXTRA), which
  // Emulator::Load hands to the on_install_pkgs callback. The second kind
  // arrives as emulator paths into the disc itself, so the reader decrypts
  // them where they lie; both write their content into memory files. `whence`
  // names the list for the log and for the sentence a failure leaves behind,
  // and `names` is what to call each file in that sentence: a project's own
  // packages are grafted first, so the path the reader is handed is a memory
  // file's and the name the person chose is the other one.
  //
  // `bootable_out`, when asked for, receives one entry per package: the path
  // of the USRDIR/EBOOT.BIN that package CREATED, or an empty string for a
  // package that created none. That is how the installer answers "was this a
  // game?" - see install_game_package, where a .pkg in the game slot is the
  // game itself.
  // Whether an installed package's files are references to it (the normal
  // case) or copies in memory, as they were before chimera#300. Only the test
  // script's negative control turns it off.
  bool g_package_references = true;

  bool install_pkg_paths(const std::vector<std::string>& paths, const std::vector<std::string>& names, const char* whence,
                         std::deque<std::string>* bootable_out = nullptr)
  {
    if (paths.empty())
      return true;
    std::deque<package_reader> readers;
    for (size_t i = 0; i < paths.size(); i++)
    {
      readers.emplace_back(paths[i]);
      if (!readers.back().is_valid())
      {
        g_install_error = std::string("error.not_package" TEXT_ARG) + names[i];
        return false;
      }
      // A package the reader reads out of the memory filesystem (the project's
      // own) is told its encryption, so the files the install writes are kept
      // as references to the package rather than as copies in memory
      // (memfs_mark_package, chimera#300). A disc's packages are read through
      // the disc and stay as they were.
      const std::string memfs_prefix = chimera::memfs_root + "/";
      const PKGHeader& header = readers.back().get_header();
      if (g_package_references && paths[i].rfind(memfs_prefix, 0) == 0 && header.pkg_platform == PKG_PLATFORM_TYPE_PS3 &&
          chimera::memfs_mark_package(paths[i].substr(memfs_prefix.size()), header.data_offset, header.data_size,
                                      header.pkg_type == PKG_RELEASE_TYPE_DEBUG, readers.back().chimera_dec_key().data(),
                                      reinterpret_cast<const u8*>(&header.klicensee), reinterpret_cast<const u8*>(&header.qa_digest)))
        chimera_log.notice("package %s: what it installs is served from the package itself", names[i]);
      const auto& meta = readers.back().get_metadata();
      // the title id is a fixed field, NUL-padded: cut it, or the line ends there
      chimera_log.notice("package %s (from %s): title %s, install dir %s, content type 0x%x, %u entries", names[i], whence,
                         meta.title_id.c_str(), meta.install_dir.c_str(), static_cast<u32>(meta.content_type),
                         static_cast<u32>(readers.back().get_header().file_count));
    }
    std::deque<std::string> bootable;
    const package_install_result r = package_reader::extract_data(readers, bootable, true);
    if (r.error != package_install_result::error_type::no_error)
    {
      g_install_error = r.error == package_install_result::error_type::app_version
                            ? std::string("error.package_version" TEXT_INNER) + r.version.expected + TEXT_INNER + r.version.installed : std::string("error.package_not_installed");
      return false;
    }
    for (package_reader& reader : readers)
    {
      if (reader.get_result() != package_reader::result::success)
      {
        g_install_error = "error.package_not_installed";
        return false;
      }
    }
    chimera_log.notice("%zu package(s) from %s installed into the machine (%zu bytes of memory files)", readers.size(), whence,
                       chimera::memfs_bytes());
    if (bootable_out)
      *bootable_out = std::move(bootable);
    return true;
  }

  EmuCallbacks make_callbacks()
  {
    EmuCallbacks cb{};

    cb.call_from_main_thread = [](std::function<void()> func, atomic_t<u32>* wake_up)
    {
      if (vsched_current_id() == 0)
      {
        // already on the driver thread: run it now, in order with whatever
        // the driver was doing
        func();
        if (wake_up)
        {
          *wake_up = 1;
          wake_up->notify_one();
        }
        return;
      }
      g_main_queue.push_back({std::move(func), wake_up});
      if (getenv("CHIMERA_TRACE"))
        fprintf(stderr, "[chimera] main-thread task queued from thread %u (queue %zu)\n", vsched_current_id(), g_main_queue.size());
      g_main_word++;
      g_main_word.notify_one();
    };
    cb.try_to_quit = [](bool, std::function<void()>) { return false; };

    // Upstream's desktop resolve_path is Qt's canonical path, which carries NO
    // trailing separator, and Emulator::Load leans on that: it appends its own
    // '/' to a resolved directory and then cuts a boot path with the result's
    // length (the from_hdd0_game and dev_flash branches). The default callback
    // is the identity, which leaves the separator on, so the cut takes one
    // character too many and a title installed on the console's hard disk -
    // which is what a .pkg game is - would boot with a mangled argv[0] and a
    // game directory one letter short. There is nothing else to canonicalise
    // in the memory filesystem: it has no links, no relative paths and one
    // spelling per file. So the whole job is the separator.
    cb.resolve_path = [](std::string_view p)
    {
      std::string s{p};
      while (s.size() > 1 && s.back() == '/')
        s.pop_back();
      return s;
    };
    cb.resolve_path_may_not_exist = cb.resolve_path;

    cb.init_gs_render = [](utils::serial* ar)
    {
      switch (g_cfg.video.renderer.get())
      {
      case video_renderer::null:
        g_fxo->init<rsx::thread, named_thread<NullGSRender>>(ar);
        break;
#ifdef CHIMERA_GL_BRIDGE
      case video_renderer::opengl:
        g_fxo->init<rsx::thread, named_thread<GLGSRender>>(ar);
        break;
#endif
#ifdef CHIMERA_VK_BRIDGE
      case video_renderer::vulkan:
        g_fxo->init<rsx::thread, named_thread<VKGSRender>>(ar);
        break;
#endif
      default:
        fmt::throw_exception("chimera: renderer %s is not wired yet", g_cfg.video.renderer.get());
      }
    };
    cb.get_gs_frame = []() -> std::unique_ptr<GSFrameBase> { return std::make_unique<headless_frame>(); };
    cb.close_gs_frame = []() {};

    cb.init_kb_handler = []() { ensure(g_fxo->init<KeyboardHandlerBase, NullKeyboardHandler>(Emu.DeserialManager())); };
    cb.init_mouse_handler = []() { ensure(g_fxo->init<MouseHandlerBase, NullMouseHandler>(Emu.DeserialManager())); };
    cb.init_pad_handler = [](std::string_view title_id)
    {
      ensure(g_fxo->init<named_thread<pad_thread>>(nullptr, nullptr, title_id));
      // the pad thread announces itself once it has bound its handlers
      while (!pad::g_started)
      {
        vsched_yield_default();
      }
    };

    cb.get_audio = []() -> std::shared_ptr<AudioBackend> { return std::make_shared<NullAudioBackend>(); };
    cb.get_audio_enumerator = [](u64) -> std::shared_ptr<audio_device_enumerator> { return std::make_shared<null_enumerator>(); };
    cb.get_camera_handler = []() -> std::shared_ptr<camera_handler_base> { return std::make_shared<null_camera_handler>(); };
    cb.get_music_handler = []() -> std::shared_ptr<music_handler_base> { return std::make_shared<null_music_handler>(); };

    cb.get_msg_dialog = []() -> std::shared_ptr<MsgDialogBase> { return {}; };
    cb.get_osk_dialog = []() -> std::shared_ptr<OskDialogBase> { return {}; };
    cb.get_save_dialog = []() -> std::unique_ptr<SaveDialogBase> { return std::make_unique<overlay_save_dialog>(); };
    cb.get_sendmessage_dialog = []() -> std::shared_ptr<SendMessageDialogBase> { return {}; };
    cb.get_recvmessage_dialog = []() -> std::shared_ptr<RecvMessageDialogBase> { return {}; };
    cb.get_trophy_notification_dialog = []() -> std::unique_ptr<TrophyNotificationBase> { return {}; };

    cb.on_run = [](bool) {};
    cb.on_pause = []() {};
    cb.on_resume = []() {};
    cb.on_stop = []() {};
    cb.on_ready = []() {};
    cb.on_missing_fw = []() { fail("error.no_firmware"); };
    cb.on_emulation_stop_no_response = [](std::shared_ptr<atomic_t<bool>> closed, int seconds)
    {
      if (!closed || !*closed)
      {
        chimera_log.error("stopping the emulator took %d seconds of machine time", seconds);
      }
    };
    cb.on_save_state_progress = [](std::shared_ptr<atomic_t<bool>>, stx::shared_ptr<utils::serial>, stx::atomic_ptr<std::string>*, std::shared_ptr<void>) {};
    cb.enable_disc_eject = [](bool) {};
    cb.enable_disc_insert = [](bool) {};
    cb.handle_taskbar_progress = [](s32, s32) {};
    cb.update_emu_settings = []() {};
    cb.save_emu_settings = []() {};

    // the console's own messages, in English, from rpcs3's table (gen-assets.py)
    cb.get_localized_string = [](localized_string_id id, const char* args) -> std::string { return localized_text(id, args); };
    cb.get_localized_u32string = [](localized_string_id id, const char* args) -> std::u32string
    {
      // the table is rpcs3's English: UTF-8, of which every byte below 0x80 is
      // its own code point and the few above it (a trade mark sign) are decoded
      const std::string utf8 = localized_text(id, args);
      std::u32string out;
      for (size_t i = 0; i < utf8.size();)
      {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        const int extra = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
        char32_t cp = extra == 0 ? c : c & (0x3F >> extra);
        for (int k = 1; k <= extra && i + k < utf8.size(); k++)
          cp = (cp << 6) | (static_cast<unsigned char>(utf8[i + k]) & 0x3F);
        out.push_back(cp);
        i += extra + 1;
      }
      return out;
    };
    cb.get_localized_setting = [](const cfg::_base*, u32) -> std::string { return {}; };
    cb.get_photo_path = [](std::string_view) -> std::string { return {}; };
    cb.play_sound = [](const std::string&, std::optional<f32>) {};
    cb.get_image_info = [](const std::string&, std::string&, s32&, s32&, s32&) { return false; };
    cb.get_scaled_image = [](const std::string&, s32, s32, s32&, s32&, u8*, bool) { return false; };
    cb.get_font_dirs = []() -> std::vector<std::string> { return {}; };
    // The content a disc carries for the console to INSTALL before it runs the
    // game: PS3_GAME/INSDIR, PS3_GAME/PKGDIR and PS3_EXTRA hold .pkg files, and
    // a real PS3 installs them to /dev_hdd0/game the first time the disc goes
    // in. Emulator::Load finds them, hands the list here, and a refusal is the
    // whole of "Game install failed" - which is what a stub returning false
    // made of every such disc (chimera#108). They install exactly as the
    // project's own packages do, into the memory filesystem: the paths are
    // already the emulator's (the ISO's virtual device, or the memory files a
    // disc archive was grafted into), so the reader reads them where they lie.
    cb.on_install_pkgs = [](const std::vector<std::string>& pkgs, bool) { return install_pkg_paths(pkgs, pkgs, "the disc"); };
    cb.add_breakpoint = [](u32) {};
    cb.display_sleep_control_supported = []() { return false; };
    cb.enable_display_sleep = [](bool) {};
    cb.check_microphone_permissions = []() {};
    cb.make_video_source = []() -> std::unique_ptr<video_source> { return nullptr; };
    cb.enable_gamemode = [](bool) {};
    cb.get_database_config = [](const std::string&) -> std::string { return {}; };
    return cb;
  }

  // What the RPCS3 compatibility list and wiki say about a title, as one
  // sentence with its source: printed at boot, and shown by the frontend
  // beside the settings when a project is made.
  std::string wiki_note(const std::string& tid, const std::string& why_none = {})
  {
    const chimera_wiki_entry* w = chimera_wiki_find(tid.c_str());
    std::string line;
    // a text each, a line each: keys of languages/en.json; the wiki's own
    // words (its status, the settings it names) are its, and go as they are
    if (tid.empty() && !why_none.empty())
      line = std::string("suggest.why_none" TEXT_ARG) + why_none;
    else if (tid.empty())
      line = "suggest.no_title_id";
    else if (!w)
      line = std::string("suggest.not_listed" TEXT_ARG) + tid + TEXT_ARG + chimera_wiki_compat_snapshot;
    else
    {
      // the STATUS is the compatibility list's; the SETTINGS are the wiki's
      line = std::string("suggest.status" TEXT_ARG) + chimera_wiki_compat_snapshot + TEXT_ARG + w->title + TEXT_ARG + tid +
             TEXT_ARG + w->status;
      if (w->kind == 'p')
        line += TEXT_LINE "suggest.no_page";
      else if (w->kind == 'u')
        line += std::string(TEXT_LINE "suggest.page_unread" TEXT_ARG) + chimera_wiki_snapshot + TEXT_ARG + w->page;
      else
      {
        if (w->kind == 'n')
          line += std::string(TEXT_LINE "suggest.wiki_none" TEXT_ARG) + chimera_wiki_snapshot;
        else if (*w->apply && *w->unsupported)
          line += std::string(TEXT_LINE "suggest.wiki_both" TEXT_ARG) + chimera_wiki_snapshot + TEXT_ARG + w->apply + TEXT_ARG +
                  w->unsupported;
        else if (*w->apply)
          line += std::string(TEXT_LINE "suggest.wiki_apply" TEXT_ARG) + chimera_wiki_snapshot + TEXT_ARG + w->apply;
        else
          line += std::string(TEXT_LINE "suggest.wiki_unsupported" TEXT_ARG) + chimera_wiki_snapshot + TEXT_ARG + w->unsupported;
        line += std::string(TEXT_LINE "suggest.source" TEXT_ARG) + w->page;
      }
    }
    return line;
  }

  // The title id in a PARAM.SFO's bytes, or "" when they are not one.
  std::string title_id_in_sfo(std::vector<u8> bytes)
  {
    if (bytes.size() < 20)
      return {};
    const psf::registry sfo = psf::load_object(fs::make_stream(std::move(bytes)), "PARAM.SFO");
    return std::string(psf::get_string(sfo, "TITLE_ID"));
  }

  // The title id in a disc's PS3_DISC.SFB, which sits in the clear at the root
  // of every PS3 disc even when its data regions are encrypted: a ".SFB"
  // header, then 0x20-byte entries - a key name, a big-endian offset and a
  // length - and the values they point at.
  std::string title_id_in_sfb(const std::vector<u8>& b)
  {
    if (b.size() < 0x40 || std::memcmp(b.data(), ".SFB", 4) != 0)
      return {};
    for (size_t at = 0x20; at + 0x20 <= b.size() && at < 0x200; at += 0x20)
    {
      if (std::memcmp(b.data() + at, "TITLE_ID", 9) != 0)  // with its NUL
        continue;
      const auto be32 = [&](size_t o) { return (u32{b[o]} << 24) | (u32{b[o + 1]} << 16) | (u32{b[o + 2]} << 8) | u32{b[o + 3]}; };
      const u32 off = be32(at + 0x10), len = be32(at + 0x14);
      if (off >= b.size() || len > 16 || off + len > b.size())
        return {};
      std::string id(reinterpret_cast<const char*>(b.data() + off), len);
      id.erase(std::remove(id.begin(), id.end(), '-'), id.end());  // "BLUS-30000" on some discs
      while (!id.empty() && id.back() == '\0')
        id.pop_back();
      return id;
    }
    return {};
  }

  // Which game this file is, BEFORE anything boots, from the same files the
  // boot reads: a package's content id, a disc image's or a disc archive's
  // PARAM.SFO (or, for an image, PS3_DISC.SFB). "" for an executable alone,
  // which carries no id.
  std::string title_id_of(const char* game_path, std::string& why_none)
  {
    const std::string path = game_path ? game_path : "";
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto ends = [&](const char* suffix) { return lower.size() >= std::strlen(suffix) && lower.compare(lower.size() - std::strlen(suffix), std::string::npos, suffix) == 0; };

    if (ends(".pkg"))
    {
      // the header's content id, "UP0001-BLUS30000_00-...", at 0x30
      std::FILE* f = std::fopen(path.c_str(), "rb");
      if (!f)
        return {};
      char head[0x60] = {};
      const size_t n = std::fread(head, 1, sizeof head, f);
      std::fclose(f);
      if (n < 0x49 || std::memcmp(head, "\177PKG", 4) != 0 || head[0x36] != '-')
        return {};
      return std::string(head + 0x37, 9);
    }
    if (ends(".iso"))
    {
      iso_archive arc(path);
      if (!arc.is_valid())
        return {};
      if (arc.is_file("PS3_GAME/PARAM.SFO"))
      {
        const std::string id(psf::get_string(arc.open_psf("PS3_GAME/PARAM.SFO"), "TITLE_ID"));
        if (!id.empty())
          return id;
      }
      if (arc.is_file("PS3_DISC.SFB"))
        if (std::unique_ptr<fs::file_base> f = arc.open("PS3_DISC.SFB"))
        {
          std::vector<u8> b(0x400);
          b.resize(f->read_at(0, b.data(), b.size()));
          return title_id_in_sfb(b);
        }
      return {};
    }
    if (ends(".zip") || ends(".7z"))
    {
      // the shallowest PS3_GAME/PARAM.SFO: the disc root may be the archive's
      // or one folder down, as the boot finds it
      std::string err;
      const auto pick = [](const auto& entries) {
        size_t best = SIZE_MAX, depth = SIZE_MAX;
        for (size_t i = 0; i < entries.size(); i++)
        {
          const std::string& p = entries[i].path;
          const std::string tail = "PS3_GAME/PARAM.SFO";
          if (p.size() < tail.size() || p.compare(p.size() - tail.size(), tail.size(), tail) != 0)
            continue;
          if (p.size() > tail.size() && p[p.size() - tail.size() - 1] != '/')
            continue;
          const size_t d = static_cast<size_t>(std::count(p.begin(), p.end(), '/'));
          if (d < depth)
            best = i, depth = d;
        }
        return best;
      };
      std::vector<u8> bytes;
      if (ends(".zip"))
      {
        auto index = std::make_shared<chimera::zip_index>();
        if (!chimera::zip_open(path, *index, err))
        {
          why_none = std::string("suggest.archive_unreadable" TEXT_INNER) + err;
          return {};
        }
        const size_t i = pick(index->entries);
        if (i == SIZE_MAX)
        {
          why_none = "suggest.no_param_sfo";
          return {};
        }
        chimera::zip_stream in(index, i);
        bytes.resize(64 * 1024);
        bytes.resize(in.read_at(0, bytes.data(), bytes.size()));
      }
      else
      {
        auto index = std::make_shared<chimera::sz_index>();
        if (!chimera::sz_open(path, *index, err))
        {
          why_none = std::string("suggest.archive_unreadable" TEXT_INNER) + err;
          return {};
        }
        if (index->solid)
        {
          // refused at boot too, and slow to reach into
          why_none = "suggest.solid";
          return {};
        }
        const size_t i = pick(index->entries);
        if (i == SIZE_MAX)
        {
          why_none = "suggest.no_param_sfo";
          return {};
        }
        chimera::sz_stream in(index, i);
        bytes.resize(64 * 1024);
        bytes.resize(in.read_at(0, bytes.data(), bytes.size()));
      }
      return title_id_in_sfo(std::move(bytes));
    }
    return {};
  }

  // A JSON string literal.
  std::string json_string(const std::string& text)
  {
    std::string out = "\"";
    for (const unsigned char c : text)
    {
      if (c == '"' || c == '\\')
        out += '\\', out += static_cast<char>(c);
      else if (c < 0x20)
        out += fmt::format("\\u%04x", c);
      else
        out += static_cast<char>(c);
    }
    return out + "\"";
  }

  // The settings the RPCS3 wiki recommends per game, as this core's own: the
  // name a project records, and the node of rpcs3's configuration it sets.
  // Most take rpcs3's own spelling of the value (the wiki's too), so a value is
  // handed to the node's own parser and a spelling it does not know is refused
  // rather than guessed. The few that are not one node to one value are
  // translated in apply_options. Their defaults (waterbox.config) are what the
  // core ran with before they were settings, so no existing project's machine
  // moves.
  struct option_node
  {
    const char* name;
    cfg::_base* node;
  };

  std::vector<option_node> option_nodes()
  {
    return {
        {"resolutionScaleThreshold", &g_cfg.video.min_scalable_dimension},
        {"frameLimit", &g_cfg.video.frame_limit},
        {"sleepTimersAccuracy", &g_cfg.core.sleep_timers_accuracy},
        {"vblankRate", &g_cfg.video.vblank_rate},
        {"vblankNtscFixup", &g_cfg.video.vblank_ntsc},
        {"multithreadedRsx", &g_cfg.video.multithreaded_rsx},
        {"disableVertexCache", &g_cfg.video.disable_vertex_cache},
        {"strictRenderingMode", &g_cfg.video.strict_rendering_mode},
        {"accurateRsxReservationAccess", &g_cfg.core.rsx_accurate_res_access},
        {"spuBlockSize", &g_cfg.core.spu_block_size},
        {"spuXfloatAccuracy", &g_cfg.core.spu_xfloat_accuracy},
        {"handleRsxMemoryTiling", &g_cfg.video.handle_tiled_memory},
        {"forceCpuBlit", &g_cfg.video.force_cpu_blit_processing},
        {"antiAliasing", &g_cfg.video.antialiasing_level},
        {"writeDepthBuffer", &g_cfg.video.write_depth_buffer},
        {"readDepthBuffer", &g_cfg.video.read_depth_buffer},
        {"resolutionScale", &g_cfg.video.resolution_scale_percent},
        {"driverWakeUpDelay", &g_cfg.video.driver_wakeup_delay},
        {"shaderQuality", &g_cfg.video.shader_precision},
        {"allowHostGpuLabels", &g_cfg.video.host_label_synchronization},
        {"disableZcullQueries", &g_cfg.video.disable_zcull_queries},
        {"emulateSpecialDepthComparison", &g_cfg.video.emulate_depth_compare},
        {"shaderMode", &g_cfg.video.shadermode},
        {"preferredSpuThreads", &g_cfg.core.preferred_spu_threads},
        {"accurateSpuDma", &g_cfg.core.spu_accurate_dma},
        {"defaultResolution", &g_cfg.video.resolution},
        {"maxSpursThreads", &g_cfg.core.max_spurs_threads},
        {"rsxFifoAccuracy", &g_cfg.core.rsx_fifo_accuracy},
        {"disableSpuGetllarSpinOptimization", &g_cfg.core.spu_getllar_spin_optimization_disabled},
        {"debugConsoleMode", &g_cfg.core.debug_console_mode},
        {"accuratePpu128Reservations", &g_cfg.core.ppu_128_reservations_loop_max_length},
        {"ppuThreads", &g_cfg.core.ppu_threads},
        {"lodBiasOffset", &g_cfg.video.texture_lod_bias},
        {"spuLoopDetection", &g_cfg.core.spu_loop_detection},
    };
  }

  bool apply_options(bool have_firmware)
  {
    const std::vector<option_node> nodes = option_nodes();
    for (const auto& [name, value] : s_options)
    {
      bool ok = true;
      if (name == "zcullAccuracy")
      {
        // one choice in rpcs3's own dialog, two nodes underneath
        ok = value == "Precise" || value == "Approximate" || value == "Relaxed";
        g_cfg.video.precise_zpass_count.set(value == "Precise");
        g_cfg.video.relaxed_zcull_sync.set(value == "Relaxed");
      }
      else if (name == "anisotropicFilter")
      {
        // "Auto" is the game's own choice; otherwise an override level
        const int level = value == "Auto" ? 0 : atoi(value.c_str());
        ok = value == "Auto" || value == "2x" || value == "4x" || value == "8x" || value == "16x";
        g_cfg.video.anisotropic_level_override.set(level);
      }
      else if (name == "delayOddMfcCommands")
      {
        // rpcs3's dialog writes 1 into the shuffling limit for this box
        g_cfg.core.mfc_transfers_shuffling.set(value == "true" ? 1 : 0);
      }
      else if (name == "firmwareLibraries")
      {
        // libraries run from the firmware (LLE) instead of rpcs3's own
        // (HLE); with no firmware there is nothing to run them from, and
        // with firmware every library already is (set_set({}) above) unless
        // rpcs3 keeps it HLE by default, which is what naming one here undoes
        if (have_firmware)
        {
          std::set<std::string> libs;
          size_t at = 0;
          while (at < value.size())
          {
            size_t end = value.find(',', at);
            if (end == std::string::npos)
              end = value.size();
            std::string lib = value.substr(at, end - at);
            while (!lib.empty() && lib.front() == ' ')
              lib.erase(0, 1);
            while (!lib.empty() && lib.back() == ' ')
              lib.pop_back();
            if (!lib.empty())
              libs.insert(lib + ":lle");
            at = end + 1;
          }
          g_cfg.core.libraries_control.set_set(std::move(libs));
        }
      }
      else
      {
        cfg::_base* node = nullptr;
        for (const option_node& n : nodes)
          if (name == n.name)
            node = n.node;
        if (!node)
          continue;  // not an rpcs3 node: one of the settings read elsewhere
        ok = node->from_string(value);
      }
      if (!ok)
      {
        fail(std::string("error.bad_setting" TEXT_ARG) + name + TEXT_ARG + value);
        return false;
      }
      chimera_log.notice("setting %s = %s", name, value);
    }
    return true;
  }

  // The machine: every knob that would make two runs differ, pinned.
  void pin_configuration()
  {
    g_cfg.core.ppu_decoder.set(ppu_decoder_type::_static);
    g_cfg.core.spu_decoder.set(spu_decoder_type::_static);
    // the SPU decoder is part of the machine: the recompiler charges the
    // clock per function entry and per loop iteration (patch 0016) where the
    // interpreter charges per instruction, so the two machines keep slightly
    // different time. The setting decides; the runners may override it
    // through CHIMERA_SPU_DECODER for experiments.
    const char* spu = getenv("CHIMERA_SPU_DECODER");
    if (!spu)
      spu = s_spu_decoder;
    g_cfg.core.spu_decoder.set(!strcmp(spu, "asmjit") ? spu_decoder_type::asmjit : spu_decoder_type::_static);
    const char* ppu = getenv("CHIMERA_PPU_DECODER");
    if (!ppu)
      ppu = s_ppu_decoder;
    g_cfg.core.ppu_decoder.set(!strcmp(ppu, "llvm") ? ppu_decoder_type::llvm : ppu_decoder_type::_static);
    // a precompile session compiles for the recompiler whatever the run's
    // setting says: there is nothing else to precompile
    if (s_precompile_count > 0)
      g_cfg.core.ppu_decoder.set(ppu_decoder_type::llvm);
    // the LLVM recompilers, when built in: one compile thread (the machine's
    // scheduler is the only scheduler, and one order is one machine), a
    // fixed target CPU so the generated code is the same on every machine
    // that can run it, and no precompilation of every module at boot
    g_cfg.core.llvm_threads.set(1);
    g_cfg.core.llvm_cpu.from_string("x86-64-v3");
    g_cfg.core.llvm_precompilation.set(false);
    g_cfg.core.spu_cache.set(false);
    g_cfg.core.llvm_precompilation.set(false);
    g_cfg.core.spu_loop_detection.set(false);
    g_cfg.core.use_accurate_dfma.set(true);
    g_cfg.core.ppu_threads.set(2);
    g_cfg.core.clocks_scale.set(100);
    g_cfg.core.max_cpu_preempt_count_per_frame.set(0);
    g_cfg.core.thread_scheduler.set(thread_scheduler_mode::os);
    // the GL renderer only when asked for AND a GPU bridge was installed;
    // otherwise the null renderer, and the frontend is told (IsGpuActive)
    s_gpu = s_renderer_opengl && chimera_rpcs3_gpu_bridge_present && chimera_rpcs3_gpu_bridge_present();
    // the Vulkan renderer when asked for; chimera_rpcs3_init has already
    // refused the project when no Vulkan device was handed over
    s_vulkan = s_renderer_vulkan && chimera_rpcs3_vulkan_bridge_present && chimera_rpcs3_vulkan_bridge_present();
    s_gpu = s_gpu || s_vulkan;
    g_cfg.video.renderer.set(s_vulkan ? video_renderer::vulkan : s_gpu ? video_renderer::opengl : video_renderer::null);
    if (s_gpu)
    {
      // one real context: shaders compile inline on the RSX thread, no
      // worker contexts, no async interpreter fallback
      g_cfg.video.shader_compiler_threads_count.set(0);
      g_cfg.video.shadermode.set(shader_mode::recompiler);
      // a finished color buffer is written back into the console's memory,
      // as the RSX's is: a game that draws from its own picture (Oblivion's
      // save thumbnail) reads pixels there, not black
      g_cfg.video.write_color_buffers.set(s_write_color_buffers);
      g_cfg.video.read_color_buffers.set(s_read_color_buffers);
      // the flipped image is read back for the frame consumer every frame
      g_recording_mode = recording_mode::rpcs3;
    }
    // The console's own flip pacing and no frame limiter. Chimera drives the
    // frames itself, so the core must never self-limit - and rpcs3's limiter
    // ("auto", what this pinned before) is served by handle_emu_flip putting
    // the RSX thread to sleep (lv2_obj::wait_timeout) until its next flip
    // slot. On a desktop that sleep is host time; here it is the MACHINE's
    // time, spent by the thread that is also the FIFO puller, and a game that
    // queues a flip every vblank while its render thread waits on a fence
    // got: sleep out the frame, flip, execute one pushbuffer command, repeat
    // (chimera#125: Mortal Kombat's get moved 18,124 bytes in 1500 frames,
    // twelve bytes a frame, with 21,860 unread). A sleep denominated in
    // emulated time is a determinism hazard on its own.
    //
    // "_ps3" and not "none": with no pacing at all a flip completes the moment
    // it is asked for, and flip.elf - which waits for each flip before drawing
    // the next - reported 1454 flips in 120 frames instead of 120; no console
    // presents twelve frames a vblank. "_ps3" holds a VSYNC-mode flip until
    // the next vblank EVENT (machine time, posted by the vblank thread at
    // vblank_rate below), recording it as async_flip_requested and returning
    // to the FIFO meanwhile, which is what the hardware does; a game in HSYNC
    // mode flips at once. Not "infinite": sys_rsx posts an extra vblank per
    // display-queue command in that mode. See docs/PLAN.md.
    g_cfg.video.frame_limit.set(frame_limit_type::_ps3);
    g_cfg.video.vblank_rate.set(60);
    g_cfg.video.vblank_ntsc.set(false);
    g_cfg.video.multithreaded_rsx.set(false);
    g_cfg.audio.renderer.set(audio_renderer::null);
    // the null backend resolves no layout of its own, and the downmixer
    // refuses "automatic": two channels, the frontend's shape
    g_cfg.audio.channel_layout.set(audio_channel_layout::stereo);
    g_cfg.audio.enable_buffering.set(false);
    g_cfg.audio.enable_time_stretching.set(false);
    g_cfg.io.keyboard.set(keyboard_handler::null);
    g_cfg.io.mouse.set(mouse_handler::null);
    g_cfg.io.camera.set(camera_handler::null);
    g_cfg.io.move.set(move_handler::null);
    g_cfg.io.pad_mode.set(pad_handler_mode::single_threaded);
    g_cfg.io.mouse_based_gyro_enabled.set(false);
    g_cfg.sys.console_time_offset.set(0);
    g_cfg.sys.system_name.from_string("Chimera");
    g_cfg.sys.console_psid.from_string("0x0000000000000000");
    g_cfg.misc.autostart.set(false);
    g_cfg.misc.enable_gamemode.set(false);
    // The disc's own boot jingle, played by an OVERLAY and not by the machine.
    // It is not part of the emulated audio, it needs a video source the host
    // side of a headless build does not have, and asking for one is fatal
    // (overlay_audio.cpp ensure()s the callback) - which is how a game with a
    // SND0.AT3 on it killed the core before it drew a frame.
    g_cfg.misc.play_music_during_boot.set(false);
    // "Mouse and keyboard are now used as pad": an overlay hint for a desktop
    // user who toggled which device the pointer drives. Here nothing toggles -
    // the frontend is the pad - and the hint was drawn over every game's first
    // frames (chimera#104).
    g_cfg.misc.show_mouse_and_keyboard_toggle_hint.set(false);
    // no firmware yet: the two startup libraries are HLE, nothing is loaded
    // from dev_flash (M3 turns this around)
    g_cfg.core.libraries_control.set_set({"liblv2.sprx:hle", "libsysmodule.sprx:hle"});
  }


  // The PS3 firmware, from Sony's PS3UPDAT.PUP, decrypted into /dev_flash of
  // the memory filesystem: rpcs3's own pipeline (pup_object -> the packages
  // TAR -> per package SCEDecrypter -> TAR extract through the VFS), which
  // upstream keeps behind a Qt dialog. Runs before the seal, so the firmware
  // is baseline, not savestate. Returns the version string, empty on failure.
  std::string install_firmware(const std::string& pup_path)
  {
    fs::file pup_f(pup_path);
    if (!pup_f)
    {
      fail(std::string("error.firmware_not_opened" TEXT_ARG) + pup_path);
      return {};
    }
    pup_object pup(std::move(pup_f));
    if (pup.operator pup_error() != pup_error::ok)
    {
      fail(std::string("error.firmware_not_pup" TEXT_ARG) + pup.get_formatted_error());
      return {};
    }
    fs::file update_files_f = pup.get_file(0x300);
    if (!update_files_f || !update_files_f.size())
    {
      fail("error.firmware_no_packages");
      return {};
    }
    std::string version;
    if (fs::file v = pup.get_file(0x100))
    {
      version = v.to_string();
      if (const usz nl = version.find('\n'); nl != umax)
        version.erase(nl);
    }
    tar_object update_files(update_files_f);
    auto names = update_files.get_filenames();
    std::erase_if(names, [](const std::string& n) { return n.find("dev_flash_") == umax; });
    if (names.empty())
    {
      fail("error.firmware_no_dev_flash");
      return {};
    }
    // tar_object::extract writes through the VFS: /dev_flash must point at ours
    vfs::mount("/dev_flash", g_cfg_vfs.get_dev_flash());
    for (const auto& name : names)
    {
      auto stream = update_files.get_file(name);
      if (!stream)
      {
        fail(std::string("error.firmware_package_missing" TEXT_ARG) + name);
        return {};
      }
      if (stream->m_file_handler)
      {
        stream->m_file_handler->handle_file_op(*stream, 0, stream->get_size(umax), nullptr);
      }
      fs::file update_file = fs::make_stream(std::move(stream->data));
      SCEDecrypter self_dec(update_file);
      self_dec.LoadHeaders();
      self_dec.LoadMetadata(SCEPKG_ERK, SCEPKG_RIV);
      self_dec.DecryptData();
      auto dev_flash_tar_f = self_dec.MakeFile();
      if (dev_flash_tar_f.size() < 3)
      {
        fail(std::string("error.firmware_package_encrypted" TEXT_ARG) + name);
        return {};
      }
      tar_object dev_flash_tar(dev_flash_tar_f[2]);
      if (!dev_flash_tar.extract())
      {
        fail(std::string("error.firmware_package_not_extracted" TEXT_ARG) + name);
        return {};
      }
    }
    return version;
  }
}  // namespace

std::shared_ptr<PadHandlerBase> Chimera_MakePadHandler()
{
  return std::make_shared<chimera_pad_handler>();
}

void Chimera_PadPolled(u32)
{
  g_input_read = true;
}

void Chimera_AudioBlock(const f32* samples, u32 frames, u32 channels)
{
  for (u32 i = 0; i < frames; i++)
  {
    const f32 l = samples[i * channels];
    const f32 rr = channels > 1 ? samples[i * channels + 1] : l;
    g_audio_ring.push_back(static_cast<s16>(std::clamp(l, -1.0f, 1.0f) * 32767.0f));
    g_audio_ring.push_back(static_cast<s16>(std::clamp(rr, -1.0f, 1.0f) * 32767.0f));
  }
}

extern "C" {

const char* chimera_rpcs3_error(void)
{
  return g_error.c_str();
}

// ---- save data ---------------------------------------------------------------
namespace
{
  // where the console's user keeps saves, in the memory filesystem; the user is
  // fixed (Emu.SetUsr below), so the path is
  const std::string k_user_home = "config/dev_hdd0/home/00000001/";
  const std::string k_savedata_prefix = "savedata/";

  std::string g_savedata_zip;
  std::vector<chimera::memfs_file> g_savedata_snapshot;

  // Unpacks the seed zip under the user's home. False, with g_error set, when
  // the zip is not one this core wrote.
  bool seed_savedata()
  {
    if (g_savedata_zip.empty())
      return true;
    auto index = std::make_shared<chimera::zip_index>();
    std::string error;
    if (!chimera::zip_open(g_savedata_zip, *index, error))
    {
      g_error = std::string("error.save_not_zip" TEXT_ARG) + error;
      return false;
    }
    size_t files = 0;
    for (size_t i = 0; i < index->entries.size(); i++)
    {
      const auto& e = index->entries[i];
      if (e.path.empty() || e.path.back() == '/')
        continue; // a directory entry: the files under it make it
      if (e.path.compare(0, k_savedata_prefix.size(), k_savedata_prefix) != 0 || e.path.find("..") != std::string::npos)
      {
        g_error = std::string("error.save_not_ps3" TEXT_ARG) + e.path;
        return false;
      }
      std::vector<u8> bytes(e.size);
      chimera::zip_stream stream(index, i);
      if (stream.read_at(0, bytes.data(), e.size) != e.size)
      {
        g_error = std::string("error.save_not_unpacked" TEXT_ARG) + e.path;
        return false;
      }
      chimera::memfs_put(k_user_home + e.path, bytes.data(), bytes.size());
      files++;
    }
    if (files == 0)
    {
      g_error = "error.save_empty";
      return false;
    }
    return true;
  }
}

void chimera_rpcs3_set_savedata(const char* zip_path)
{
  g_savedata_zip = zip_path ? zip_path : "";
}

// ---- packages ----------------------------------------------------------------
namespace
{
  // The .pkg files the project carries (the pkg slot), installed onto the
  // console's hard disk before the machine starts. A PS3 gets its DLC, its
  // patches and its unlocks as packages; on the console the XMB installs them
  // to /dev_hdd0/game/<content> (a licence to the user's exdata), and here
  // rpcs3's own package_reader does exactly that, into the memory filesystem,
  // before the seal - so what a package installed is baseline, never a
  // savestate's, and the same in both flavours. A package that will not
  // install fails the load: a DLC silently missing is a different game.
  //
  // What a package needs beyond itself: real DLC is encrypted content (EDAT)
  // that the game decrypts with a licence (.rap in exdata, itself a package of
  // the licence type); a package repacked to need none ("fix" packages, the
  // debug type) installs and works alone. The reader installs either kind;
  // whether the game then accepts the content is between the game and its
  // licence, and the log says so.
  std::vector<std::string> g_packages;

  bool install_packages(const std::string& root)
  {
    if (g_packages.empty())
      return true;
    chimera::memfs_mkdirs("packages");
    std::vector<std::string> paths;
    for (const std::string& name : g_packages)
    {
      const char* base = strrchr(name.c_str(), '/');
      const std::string rel = "packages/" + std::string(base ? base + 1 : name.c_str());
      if (!chimera::memfs_graft(rel, name))
      {
        g_error = std::string("error.package_not_opened" TEXT_ARG) + name;
        return false;
      }
      paths.push_back(root + rel);
    }
    if (!install_pkg_paths(paths, g_packages, "the project"))
    {
      g_error = g_install_error;
      return false;
    }
    return true;
  }

  // A .pkg in the GAME slot: a digital-only title, sold as a package and never
  // pressed on a disc, so the package is the game. A console installs it to
  // /dev_hdd0/game/<title id>/ and then boots what it installed - there is no
  // disc anywhere in the story - and that is exactly what happens here. The
  // package installs into the memory filesystem before the seal, the same
  // package_reader that installs a DLC, and the EBOOT.BIN it CREATED becomes
  // the path handed to Emulator::BootGame. rpcs3 boots an installed title by
  // that path every day: Emulator::Load sees the path is inside
  // /dev_hdd0/game, sets argv[0] and the game directory from it, and never
  // looks for a /dev_bdvd.
  //
  // Whether a package is a game is decided by WHAT IT INSTALLED, not by the
  // content type in its header: the reader reports the USRDIR/EBOOT.BIN each
  // package created, and a package that created none is content for a game -
  // downloadable content, a licence, a theme - and belongs in the Packages
  // slot. A patch for a disc game does install an EBOOT.BIN, and is told apart
  // by the PARAM.SFO it installed beside it: CATEGORY "GD" is game data for a
  // disc that has to be in the drive, and booting it alone reaches a machine
  // looking for a disc that is not there.
  //
  // What it installs is several gigabytes of /dev_hdd0, which is memory, so a
  // pkg game's machine state is as large as the game - the same as a disc
  // game that installs its data (chimera#108).
  std::string g_game_pkg_boot;
  // the game package wanted a licence and the project brought none: what makes
  // "Failed to decrypt content" a sentence somebody can act on
  bool g_game_pkg_unlicensed = false;

  // The licence files the project carries (the rap slot, titled Licences):
  // .rap and .edat. A PSN title that was paid for is NPDRM: its executable and
  // its data are encrypted, and the key is a per-account licence the console
  // keeps in the user's exdata. The licence arrives as a 16-byte .rap named
  // after the content it unlocks (UP9000-NPUA80134_00-ECHOCHROME000000.rap),
  // and rpcs3 looks for exactly that path - rpcs3::utils::get_rap_file_path,
  // which unself asks when it decrypts an NPDRM executable and unedat asks for
  // EDAT data - so the file goes in under its own name and the name is the
  // whole of the plumbing. rpcs3 turns it into a RIF key in memory
  // (rap_to_rif); nothing is written.
  //
  // An .edat licence (an unlock file, also named after its content id) goes to
  // the same folder (user-decided, 2026-11-14, chimera#583), because that is
  // where upstream's File > Install Packages/Raps/Edats puts both kinds
  // (main_window::InstallFileInExData) and where rpcs3 looks an unlock .edat up
  // (rpcs3::utils::get_c00_unlock_edat_path). Upstream keeps the name and
  // writes the extension in lower case, and so does this: a hand-written
  // project's FOO.EDAT lands as FOO.edat, which is the name rpcs3 asks for.
  //
  // A package whose header carries REQUIRE_LICENSE needs a .rap, and without
  // one the boot ends at "Failed to decrypt content" with nothing saying why -
  // which is what this slot exists to prevent.
  std::vector<std::string> g_licences;

  // the name a licence file has in exdata: its own, with the extension in
  // lower case, as upstream's InstallFileInExData writes it
  std::string exdata_name(const std::string& path)
  {
    const size_t slash = path.find_last_of('/');
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos)
      for (size_t i = dot + 1; i < name.size(); i++)
        name[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(name[i])));
    return name;
  }

  // whether the project brought a .rap (an .edat alone is not the licence a
  // REQUIRE_LICENSE package's executable is decrypted with)
  bool have_rap()
  {
    for (const std::string& path : g_licences)
    {
      const std::string name = exdata_name(path);
      if (name.size() > 4 && name.compare(name.size() - 4, 4, ".rap") == 0)
        return true;
    }
    return false;
  }

  bool install_licences()
  {
    if (g_licences.empty())
      return true;
    chimera::memfs_mkdirs(k_user_home + "exdata");
    for (const std::string& path : g_licences)
    {
      const std::string name = exdata_name(path);
      if (!chimera::memfs_graft(k_user_home + "exdata/" + name, path))
      {
        g_error = std::string("error.licence_not_opened" TEXT_ARG) + path;
        return false;
      }
      chimera_log.notice("licence %s is in the console's exdata", name);
    }
    return true;
  }

  // Whether a package's own header says it is a PATCH - an update for
  // something already installed, and not a thing to install on its own. It is
  // asked BEFORE the install, because the answer is in the header and the
  // install is gigabytes.
  //
  // This is the signal, not the CATEGORY in the PARAM.SFO. A disc game's patch
  // does say CATEGORY=GD, but a digital title's update says CATEGORY=HG, the
  // same as the game itself: it replaces the files of the very title it
  // patches, in the very directory that title lives in, so nothing about its
  // shape says "update". Super Stardust HD's 6.00 update installs into
  // /dev_hdd0/game/NPEA00014 and produces a bootable EBOOT.BIN exactly as the
  // full game does, and booting it is booting part of a game. The header is
  // honest about it: the full package is EBOOT, HDD_MC, RENAME_DIRECTORY and
  // the update is the same plus REQUIRE_LICENSE and PATCH.
  bool package_is_patch(const std::string& path, bool& requires_license, bool& valid)
  {
    package_reader reader(path);
    valid = reader.is_valid();
    if (!valid)
      return false;
    const u32 type = reader.get_metadata().package_type;
    requires_license = (type & PKG_FLAG_REQUIRE_LICENSE) != 0;
    return (type & PKG_FLAG_PATCH) != 0;
  }

  bool install_game_package(const std::string& pkg_path, const std::string& display)
  {
    bool requires_license = false, valid = false;
    const bool is_patch = package_is_patch(pkg_path, requires_license, valid);
    if (!valid)
    {
      g_error = std::string("error.not_a_package" TEXT_ARG) + display;
      return false;
    }
    if (is_patch)
    {
      g_error = "error.pkg_update";
      return false;
    }
    g_game_pkg_unlicensed = requires_license && !have_rap();
    if (g_game_pkg_unlicensed)
      chimera_log.warning("the game package says REQUIRE_LICENSE and the project carries no .rap");
    std::deque<std::string> bootable;
    if (!install_pkg_paths({pkg_path}, {display}, "the game slot", &bootable))
    {
      g_error = g_install_error;
      return false;
    }
    std::string boot;
    for (const std::string& p : bootable)
      if (!p.empty())
      {
        boot = p;
        break;
      }
    if (boot.empty())
    {
      g_error = "error.pkg_content";
      return false;
    }
    // the PARAM.SFO the package installed sits beside the USRDIR it created
    static const std::string k_tail = "USRDIR/EBOOT.BIN";
    const std::string dir = boot.size() > k_tail.size() ? boot.substr(0, boot.size() - k_tail.size()) : std::string();
    const psf::registry sfo = psf::load(dir + "PARAM.SFO").sfo;
    const std::string category(psf::get_string(sfo, "CATEGORY"));
    const std::string title_id(psf::get_string(sfo, "TITLE_ID"));
    chimera_log.notice("game package: title id %s, category %s, installed at %s", title_id, category, dir);
    if (category == "GD")
    {
      g_error = std::string("error.pkg_disc_patch" TEXT_ARG) + (title_id.empty() ? std::string("error.no_title") : title_id);
      return false;
    }
    g_game_pkg_boot = boot;
    return true;
  }
}

void chimera_rpcs3_set_package_references(int on)
{
  g_package_references = on != 0;
}

void chimera_rpcs3_add_package(const char* pkg_path)
{
  if (pkg_path && *pkg_path)
    g_packages.emplace_back(pkg_path);
}

void chimera_rpcs3_add_rap(const char* rap_path)
{
  if (rap_path && *rap_path)
    g_licences.emplace_back(rap_path);
}

int chimera_rpcs3_savedata_count(void)
{
  g_savedata_snapshot.clear();
  chimera::memfs_list(k_user_home + "savedata", g_savedata_snapshot);
  for (auto& f : g_savedata_snapshot)
    f.rel = k_savedata_prefix + f.rel;
  std::sort(g_savedata_snapshot.begin(), g_savedata_snapshot.end(), [](const auto& a, const auto& b) { return a.rel < b.rel; });
  return static_cast<int>(g_savedata_snapshot.size());
}

const char* chimera_rpcs3_savedata_name(int index)
{
  return index >= 0 && static_cast<size_t>(index) < g_savedata_snapshot.size() ? g_savedata_snapshot[index].rel.c_str() : nullptr;
}

int64_t chimera_rpcs3_savedata_size(int index)
{
  return index >= 0 && static_cast<size_t>(index) < g_savedata_snapshot.size() ? static_cast<int64_t>(g_savedata_snapshot[index].size) : 0;
}

const uint8_t* chimera_rpcs3_savedata_data(int index)
{
  return index >= 0 && static_cast<size_t>(index) < g_savedata_snapshot.size() ? g_savedata_snapshot[index].data : nullptr;
}

int chimera_rpcs3_init(const char* work_dir, const char* game_path, const char* firmware_path, const char* dkey_path)
{
  g_error.clear();
  // Everything the emulator reads or writes on its own lives in the memory
  // filesystem, identically in both flavors; the game is grafted into it
  // read-only from wherever the host put it (a path natively, a name in the
  // sandbox's file list). A work dir, when given, only receives the log.
  chimera::memfs_install();
  const std::string root = chimera::memfs_root + "/";
  g_android_executable_dir = root;
  g_android_config_dir = root + "config/";
  g_android_cache_dir = root + "cache/";
  chimera::memfs_mkdirs("config");
  chimera::memfs_mkdirs("cache");
  // the renderer's overlay icons (dialogs, the trophy notice), from the core
  chimera::memfs_mkdirs("config/Icons/ui");
  for (size_t i = 0; i < chimera_asset_count; i++)
    chimera::memfs_put(std::string("config/") + chimera_assets[i].path, reinterpret_cast<const char*>(chimera_assets[i].data), chimera_assets[i].size);
  // the saves this run starts from, before anything can look for them
  if (!seed_savedata())
    return 0;
  const bool have_firmware = firmware_path && *firmware_path;
  if (!have_firmware)
  {
    // no firmware: the gate looks for this one file on the host path; an empty
    // file satisfies it, and the startup libraries are HLE so it is never read
    chimera::memfs_put("config/dev_flash/sys/external/liblv2.sprx", "", 0);
  }
  std::string game = game_path;
  // whether the game is a disc IMAGE, which is the only shape that can arrive
  // with its data still encrypted (see iso_data_is_locked)
  bool game_is_iso = false;
  // whether the game is a PACKAGE: a digital-only title, installed onto the
  // console's hard disk and booted from there (install_game_package)
  bool game_is_pkg = false;
  std::string game_name;
  // the disc image in the memory filesystem, when the game is one: see the
  // memfs_mark_disc_image below, which waits for the log to exist
  std::string disc_image_rel;
  {
    const char* base = strrchr(game_path, '/');
    base = base ? base + 1 : game_path;
    game_name = base;

    // An archive is how a disc dumped as a FOLDER reaches this core. A
    // chimera project carries files, never directory trees, so a thousand
    // files and eighteen gigabytes have to arrive as one - and they are read
    // where they lie, never unpacked, because the sandbox has nowhere to put
    // an unpacked disc.
    const auto ends_with_ci = [](const char* str, const char* suffix) {
      const size_t n = std::strlen(str), m = std::strlen(suffix);
      if (m > n)
        return false;
      for (size_t i = 0; i < m; i++)
        if (std::tolower(static_cast<unsigned char>(str[n - m + i])) != suffix[i])
          return false;
      return true;
    };

    if (ends_with_ci(base, ".rar"))
    {
      fail("error.rar");
      return 0;
    }

    // Both archive kinds are read WHERE THEY LIE: entries stay put and bytes
    // come out as the machine asks for them, because a disc dumped as a folder
    // is tens of gigabytes and the sandbox has nowhere to unpack it. What
    // differs is the price of a seek - see sevenzip.h on solid blocks.
    const bool is_zip = ends_with_ci(base, ".zip");
    const bool is_7z = ends_with_ci(base, ".7z");
    if (is_zip || is_7z)
    {
      auto zindex = std::make_shared<chimera::zip_index>();
      auto sindex = std::make_shared<chimera::sz_index>();
      std::vector<std::string> paths;
      std::string err;

      if (is_zip)
      {
        if (!chimera::zip_open(game_path, *zindex, err))
        {
          fail(std::string("error.archive_unreadable" TEXT_ARG) + err);
          return 0;
        }
        for (const auto& e : zindex->entries)
          paths.push_back(e.path);
      }
      else
      {
        if (!chimera::sz_open(game_path, *sindex, err))
        {
          fail(std::string("error.archive_unreadable" TEXT_ARG) + err);
          return 0;
        }
        for (const auto& e : sindex->entries)
          paths.push_back(e.path);
        if (sindex->solid)
        {
          // Correct to read, and far too slow to play. A solid block is one
          // compressed stream, so reaching a file in it means decoding
          // everything before it, and a disc is read out of order all day.
          // Measured on a real dump: Ultra Street Fighter IV, 1003 files in 3
          // blocks, EBOOT.BIN 7 GB into the first one - 190 seconds to read its
          // first 64 kilobytes, and every seek backwards pays it again. That is
          // a boot measured in hours, and it would look like a hang rather than
          // a wait, so it is refused here instead.
          fail("error.7z_solid");
          return 0;
        }
      }

      // The disc root is wherever PS3_DISC.SFB sits, so an archive made of
      // the folder itself and one made of its contents both work.
      std::string prefix;
      bool found = false;
      for (const auto& path : paths)
      {
        const size_t slash = path.find_last_of('/');
        const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
        std::string upper = name;
        for (char& c : upper)
          c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (upper != "PS3_DISC.SFB")
          continue;
        const std::string here = slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
        if (!found || here.size() < prefix.size())
        {
          prefix = here;
          found = true;
        }
      }
      if (!found)
      {
        fail("error.no_disc_in_archive");
        return 0;
      }

      const std::string eboot = prefix + "PS3_GAME/USRDIR/EBOOT.BIN";
      bool has_eboot = false;
      for (const auto& path : paths)
        if (path == eboot)
        {
          has_eboot = true;
          break;
        }
      if (!has_eboot)
      {
        fail("error.no_eboot");
        return 0;
      }

      if (is_zip)
      {
        const std::shared_ptr<const chimera::zip_index> shared = zindex;
        for (size_t i = 0; i < zindex->entries.size(); i++)
          chimera::memfs_graft_zip_entry("game/disc/" + zindex->entries[i].path, shared, i, zindex->entries[i].size);
      }
      else
      {
        const std::shared_ptr<const chimera::sz_index> shared = sindex;
        for (size_t i = 0; i < sindex->entries.size(); i++)
          chimera::memfs_graft_sz_entry("game/disc/" + sindex->entries[i].path, shared, i, sindex->entries[i].size);
      }

      chimera_log.notice("disc archive: %zu files, booting %s", paths.size(), eboot);
      game = root + "game/disc/" + eboot;
    }
    else
    {
      if (!chimera::memfs_graft(std::string("game/") + base, game_path))
      {
        fail(std::string("error.game_not_opened" TEXT_ARG) + game_path);
        return 0;
      }
      game = root + "game/" + base;
      game_is_iso = ends_with_ci(base, ".iso");
      game_is_pkg = ends_with_ci(base, ".pkg");
    }
    // a Redump disc key rides next to the ISO as "<stem>.dkey", where rpcs3's
    // ISO loader looks first (Loader/ISO.cpp: the path minus its extension)
    if (dkey_path && *dkey_path && !ends_with_ci(base, ".zip") && !ends_with_ci(base, ".7z"))
    {
      std::string stem = base;
      const size_t dot = stem.rfind('.');
      if (dot != std::string::npos)
        stem.resize(dot);
      if (!chimera::memfs_graft("game/" + stem + ".dkey", dkey_path))
      {
        fail(std::string("error.dkey_not_opened" TEXT_ARG) + dkey_path);
        return 0;
      }
    }
    // Noted here, with the key beside it; acted on below, where there is a log
    // to say what the image turned out to be.
    if (game_is_iso)
      disc_image_rel = std::string("game/") + base;
  }

  // the emulator logs nowhere without a listener
  g_work = work_dir ? work_dir : "";
  if (!g_work.empty() && g_work.back() != '/')
    g_work += '/';
  if (!g_work.empty())
    fs::create_path(g_work);
  static std::unique_ptr<logs::listener> s_log = logs::make_file_listener((g_work.empty() ? root + "cache/" : g_work) + "RPCS3.log", 64 * 1024 * 1024);
  // fatal messages also reach the host's stderr: in the sandbox the log file
  // lives in memory nobody outside can read, and a thread that died is the
  // one thing worth hearing about (never machine state)
  struct fatal_to_stderr final : logs::listener
  {
    void log(u64, const logs::message& msg, std::string_view prefix, std::string_view text) override
    {
      if (static_cast<logs::level>(msg) == logs::level::fatal)
        fprintf(stderr, "rpcs3 fatal: %.*s %.*s\n", static_cast<int>(prefix.size()), prefix.data(), static_cast<int>(text.size()), text.data());
    }
  };
  static fatal_to_stderr s_fatal;
  static bool s_fatal_added = (logs::listener::add(&s_fatal), true);
  (void)s_fatal_added;

  // With the image and its key both grafted, the filesystem can read the disc
  // the way the CONSOLE reads it, which is what lets a file this game installs
  // onto the hard disk be held as a reference to the disc rather than copied
  // into the machine's memory - see "not carrying the disc twice" in memfs.cpp.
  // Here rather than beside the graft because working it out has something to
  // say and the log did not exist yet up there.
  g_disc_image_rel = disc_image_rel;
  if (!disc_image_rel.empty())
  {
    chimera::memfs_mark_disc_image(disc_image_rel);
    chimera_log.notice("disc image: %s", chimera::memfs_disc_image_is_encrypted(disc_image_rel)
                                             ? "its data regions are encrypted, and the filesystem reads it through its key"
                                             : "in the clear, read as it lies");
  }

  // The channels somebody asked to see, from whichever side could tell us:
  // CHIMERA_LOG_TRACE=chan,chan (or "all") natively, and the same list as a
  // mounted file called "logtrace" in the box, because a sandboxed guest is
  // handed no environment at all and getenv can never be the answer there.
  const auto trace_list = []() -> std::string
  {
    if (const char* trace = getenv("CHIMERA_LOG_TRACE"))
      return trace;
    std::string list;
    if (FILE* f = fopen("logtrace", "rb"))
    {
      char buf[256] = "";
      const size_t n = fread(buf, 1, sizeof buf - 1, f);
      fclose(f);
      list.assign(buf, n);
      while (!list.empty() && (list.back() == '\n' || list.back() == '\r'))
        list.pop_back();
    }
    return list;
  };

  // With any channel raised, every message also reaches stderr: raising a
  // channel's LEVEL is no use on its own when the log it is raised into is a
  // file in the memory filesystem that nothing outside the box can read. The
  // question asked here has to be the same one the levels are set from, and
  // getenv was not it: a sandboxed --log-trace raised its channels and then
  // had nowhere to put the messages, so the diagnostic did nothing in the one
  // flavor it exists for.
  struct all_to_stderr final : logs::listener
  {
    void log(u64, const logs::message&, std::string_view prefix, std::string_view text) override
    {
      fprintf(stderr, "rpcs3: %.*s %.*s\n", static_cast<int>(prefix.size()), prefix.data(),
              static_cast<int>(text.size()), text.data());
    }
  };
  static all_to_stderr s_all;
  // The frontend's core log (Tools > Export Core Log..., ce_core_log) asks for
  // the same at the levels the log already keeps, by mounting a file called
  // "corelog". It is only checked for - stat, which allocates nothing in the
  // guest - so the machine is the same with the log on or off.
  struct stat corelog_st;
  const bool corelog = stat("corelog", &corelog_st) == 0 || getenv("CHIMERA_CORE_LOG") != nullptr;
  if (!trace_list().empty() || corelog)
  {
    static bool s_all_added = (logs::listener::add(&s_all), true);
    (void)s_all_added;
  }

  vsched_init();

  Emu.SetHasGui(false);
  Emu.SetHeadless(true);
  Emu.SetSupportedRenderers({video_renderer::null, video_renderer::opengl, video_renderer::vulkan});
  Emu.SetDefaultRenderer(video_renderer::null);
  Emu.SetCallbacks(make_callbacks());
  Emu.SetUsr("00000001");
  Emu.Init();

  pin_configuration();
  if (have_firmware)
  {
    // LLE the firmware's libraries the way a PS3 does
    g_cfg.core.libraries_control.set_set({});
    const std::string pup_rel = "firmware/" + std::string(strrchr(firmware_path, '/') ? strrchr(firmware_path, '/') + 1 : firmware_path);
    if (!chimera::memfs_graft(pup_rel, firmware_path))
    {
      fail(std::string("error.firmware_unopenable" TEXT_ARG) + firmware_path);
      return 0;
    }
    g_firmware_version = install_firmware(root + pup_rel);
    if (g_firmware_version.empty())
      return 0;
    chimera_log.notice("firmware %s installed into the machine (%zu bytes of memory files)", g_firmware_version, chimera::memfs_bytes());
  }
  // the licences the project carries, into the user's exdata, before anything
  // asks for one
  if (!install_licences())
    return 0;
  // A package in the game slot IS the game: it installs onto the console's
  // hard disk FIRST, so the project's other packages - its patch, its DLC -
  // land on top of it in the order a console would install them, and the
  // machine then boots the EBOOT.BIN the install produced.
  if (game_is_pkg)
  {
    if (!install_game_package(game, game_name))
      return 0;
    game = g_game_pkg_boot;
    chimera_log.notice("the game slot holds a package: booting what it installed, %s", game);
  }
  // the project's packages, onto the console's hard disk, before the seal
  if (!install_packages(root))
    return 0;
  // The project's own choices over the pins, last: they are the machine the
  // project asked for, including where it asked for something pinned above.
  if (!apply_options(have_firmware))
    return 0;
  Emulator::SaveSettings(g_cfg.to_string(), "");

  g_tty_path = g_android_cache_dir + "TTY.log";

  // CHIMERA_LOG_TRACE=chan,chan (or "all"): those log channels at trace level,
  // for chasing a machine that goes quiet (the log is never machine state).
  // Applied again after the boot, because loading a game re-applies the
  // configured levels over the top of these.
  //
  // A sandboxed guest is handed no environment at all, so in the box the list
  // arrives as a mounted file called "logtrace" instead (run-wbx --log-trace).
  // CHIMERA_SPU_TRACE, still getenv, is native-only for that reason.
  const auto apply_log_trace = [&trace_list]
  {
    const std::string list = trace_list();
    if (list.empty())
      return;
    size_t start = 0;
    while (start <= list.size())
    {
      size_t comma = list.find(',', start);
      if (comma == std::string::npos)
        comma = list.size();
      if (comma > start)
      {
        const std::string name = list.substr(start, comma - start);
        // "all" is every channel the build registered, which is what someone
        // chasing a machine that has gone quiet actually wants
        if (name == "all")
          for (const std::string& ch : logs::get_channels())
            logs::set_level(ch, logs::level::trace);
        else
          logs::set_level(name, logs::level::trace);
      }
      start = comma + 1;
    }
  };
  apply_log_trace();
  // one line for whoever runs the core, never machine state: which renderer
  // the machine got and why
  fprintf(stderr, "chimera rpcs3: renderer %s%s\n",
          s_vulkan ? "vulkan-hw through the Vulkan bridge" : s_gpu ? "opengl-hw through the GPU bridge" : "null",
          (!s_gpu && s_renderer_opengl) ? " (opengl-hw asked for, no GPU bridge offered)" : "");

  const game_boot_result r = Emu.BootGame(game, "", true, cfg_mode::custom);
  apply_log_trace();
  run_main_queue();
  if (r != game_boot_result::no_errors)
  {
    // "Game install failed" is the whole of what the boot result says about a
    // disc whose content would not install; the reason is the sentence the
    // installer left behind.
    if (g_game_pkg_unlicensed)
      // decrypt_error, usually, and "Failed to decrypt content" on its own
      // names neither the cause nor the cure
      fail("error.needs_rap");
    else if (r == game_boot_result::install_failed && !g_install_error.empty())
      fail(std::string("error.disc_content" TEXT_ARG) + g_install_error);
    else if (game_is_iso && iso_data_is_locked(game))
      fail(dkey_path && *dkey_path ? "error.wrong_dkey" : "error.needs_dkey");
    else
      fail(std::string("error.boot_failed" TEXT_ARG) + fmt::format("%s", r));
    discard_refused_machine();
    return 0;
  }
  if (!Emu.IsReady())
  {
    fail(std::string("error.not_ready" TEXT_ARG) + std::to_string(static_cast<int>(Emu.GetStatus(false))));
    discard_refused_machine();
    return 0;
  }
  // A disc game's executable, handed over without its disc. EBOOT.BIN is the
  // entry point of a PlayStation 3 disc or package and never of a program
  // that stands on its own; Emulator::GetBdvdDir mounts /dev_bdvd only when
  // it finds a PS3_GAME directory with a valid PS3_DISC.SFB ABOVE the
  // executable, and a project hands the core FILES, never directory trees
  // (chimera docs/project.md: a file's name is a bare name; the engine
  // refuses one with a path separator), so an EBOOT.BIN lifted out of a
  // dumped disc folder arrives alone in game/ and there is no disc anywhere
  // to find.
  //
  // What follows is a machine with the program and none of its data. It boots
  // and starts its threads and every one of them then parks on a file that is
  // not there, forever, with nothing in the log louder than the game's own
  // _sys_process_get_paramsfo answering CELL_ENOENT; and a precompile session
  // sweeps Emu.GetGameDirs(), which is empty for the same reason, so it
  // reports a tidy zero modules and stores nothing. Neither of those says
  // what is wrong. Refusing here does, while the cause is still in hand. The
  // title id check keeps this to executables the machine could not identify:
  // a title that does have its PARAM.SFO is a different situation.
  // (a package game boots an EBOOT.BIN with no disc ON PURPOSE - it is the one
  // the install wrote into /dev_hdd0/game, with the rest of the game beside it)
  if (!game_is_pkg && vfs::get("/dev_bdvd").empty() && Emu.GetTitleID().empty())
  {
    std::string base = game.substr(game.find_last_of('/') + 1);
    for (char& c : base)
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (base == "EBOOT.BIN")
    {
      fail("error.eboot_alone");
      discard_refused_machine();
      return 0;
    }
  }
  if (s_precompile_count > 0)
  {
    // A precompile session: no run. Every worker compiles its share of the
    // parts of the main executable and the modules it loaded (patch 0019:
    // the part's name decides whose it is), then sweeps the game's
    // directories (and the firmware's libraries) for every Nth file. Compiled objects reach the host through
    // the cache bridge as they finish; the driver thread pumps meanwhile.
    g_chimera_precompile_index = static_cast<u32>(s_precompile_index);
    g_chimera_precompile_count = static_cast<u32>(s_precompile_count);
    // Where the machine's big regions ended up, so a fault address can be
    // ATTRIBUTED. A crash inside the sandbox names no module - the guest is
    // mapped memory, not a loaded image - so without this line an address is
    // just an address (see the 3-of-8 precompile crash, 2026-09-12).
    fprintf(stderr, "chimera regions: vm=%p sudo=%p exec=%p stat=%p jit-code-top=%p jit-data-top=%p\n",
      static_cast<void *>(vm::g_base_addr), static_cast<void *>(vm::g_sudo_addr),
      static_cast<void *>(vm::g_exec_addr), static_cast<void *>(vm::g_stat_addr),
      static_cast<void *>(jit_runtime::peek(true)), static_cast<void *>(jit_runtime::peek(false)));
    fflush(stderr);
    s_precompile_thread = std::make_unique<named_thread<std::function<void()>>>("Chimera Precompile"sv, []()
    {
      // every worker analyses and compiles its share of the parts of the
      // main executable and the modules it loaded (the part's name decides)
      ppu_initialize();
      std::vector<std::string> dirs;
      for (const std::string& d : Emu.GetGameDirs())
        dirs.emplace_back(d);
      if (s_precompile_firmware)
        dirs.emplace_back(vfs::get("/dev_flash/sys/external/"));
      chimera_ppu_precompile(dirs);
      s_precompile_done = true;
    });
    g_booted = true;
    return 1;
  }
  // WHAT THE RPCS3 WIKI SAYS ABOUT THIS GAME, with where it came from.
  // The table is a snapshot shipped inside the core (wiki-compat.json, CC BY-SA
  // 4.0, via tools/wiki-import.py), so it is versioned with the core that reads
  // it. Four cases, and they must not read alike: a page that recommends
  // settings, a page that recommends NONE (which is information - the game
  // needs no tuning), a title the wiki has no page for, and a title the
  // snapshot does not know at all. Only the last has no compatibility to give.
  //
  // This REPORTS; it applies nothing. The recommended values are named in the
  // project's own setting names so the reader can set them, but the project's
  // settings are what this machine runs on.
  {
    // for the log, the note's keys and arguments as they are, separated
    std::string line = wiki_note(Emu.GetTitleID());
    std::replace_if(line.begin(), line.end(), [](char c) { return c == '\x1f' || c == '\x1d'; }, '|');
    chimera_log.notice("%s", line);
    fprintf(stderr, "%s\n", line.c_str());
    fflush(stderr);
  }
  Emu.Run(true);
  // A third time, and this is the one that counts: Emulator::Run() calls
  // configure_logs(), which RESETS every channel and puts the configured
  // levels back - so the two calls above were undone the moment the machine
  // started. Everything the emulator logs at TRACE was therefore silently
  // missing from a --log-trace run, and the flip, the display queue, the
  // user command and the vblank are all deliberately trace-level ("to help
  // with log spam", sys_rsx.cpp). A machine that had gone quiet looked
  // quieter than it was: chimera#125 was chased for a day past a FIFO that
  // was saying exactly what it wanted, at trace.
  apply_log_trace();
  run_main_queue();
  g_booted = true;
  g_frame_base_ns = vsched_now_ns();
  g_frame_index = 0;
  // The machine is built; what the emulator put in the memory filesystem to
  // build it is baseline and costs a savestate nothing. From here the figures
  // are about what the GAME does - which is what a savestate does carry.
  chimera_log.notice("the machine is built with %zu bytes of memory files", chimera::memfs_bytes());
  chimera::memfs_mirror_reset();
  return 1;
}

// GLGSRender.cpp: the copies of the render targets describe them as they were
// before this frame ran
extern "C" void chimera_rsx_shadow_frame_begins(void);

void chimera_rpcs3_frame(void)
{
  if (!g_booted)
    return;
  chimera_rsx_shadow_frame_begins();
  g_frame_index++;
  g_input_read = false;
  // the vblank thread itself computes start + n * 1000000 / 60 in whole
  // microseconds; the frame ends on that same grid
  const u64 frame_end = g_frame_base_ns + (g_frame_index * 1000000ull / 60) * 1000ull;
  while (vsched_now_ns() < frame_end)
  {
    const u32 seen = g_main_word;
    run_main_queue();
    if (vsched_now_ns() >= frame_end)
      break;
    vsched_wait_item item = {&g_main_word, seen};
    vsched_wait(&item, 1, frame_end - vsched_now_ns());
  }
  run_main_queue();
  // audio by machine time: 48000 / 60 = 800 frames per vblank (integer),
  // silence when the machine mixed less
  const size_t want = 800;
  g_audio_frame.assign(want * 2, 0);
  const size_t have = std::min(want * 2, g_audio_ring.size());
  std::copy(g_audio_ring.begin(), g_audio_ring.begin() + have, g_audio_frame.begin());
  g_audio_ring.erase(g_audio_ring.begin(), g_audio_ring.begin() + have);
}

void chimera_rpcs3_shutdown(void)
{
  if (!g_booted)
    return;
  g_booted = false;
  s_precompile_thread.reset();  // joins
  Emu.Kill(false);
  // the emulator's own join thread tears the machine down and hands the
  // final step back to the driver thread as a task: pump until stopped
  const u64 deadline = vsched_now_ns() + 30ull * 1000000000ull;
  while (!Emu.IsStopped(true) && vsched_now_ns() < deadline)
  {
    run_main_queue();
    vsched_yield_default();
  }
  run_main_queue();
  if (!Emu.IsStopped(true))
    chimera_log.error("the emulator did not stop within 30 s of machine time (state %d)", static_cast<int>(Emu.GetStatus(false)));
}

void chimera_rpcs3_read_main_memory(uint32_t offset, uint32_t size, uint8_t* dst)
{
  // page by page: unmapped pages are zero
  u32 done = 0;
  while (done < size)
  {
    const u32 addr = offset + done;
    const u32 in_page = 4096 - (addr & 4095);
    const u32 n = std::min<u32>(in_page, size - done);
    if (vm::check_addr(addr, vm::page_readable, n))
      std::memcpy(dst + done, vm::g_base_addr + addr, n);
    else
      std::memset(dst + done, 0, n);
    done += n;
  }
}

uint8_t* chimera_rpcs3_main_memory_ptr(void)
{
  // the main block (0x00010000 for 0x0FFF0000) is mapped whole at init and
  // stays mapped: a direct view, no copy; the first 64 KiB are never mapped
  return vm::g_base_addr + 0x10000;
}

uint64_t chimera_rpcs3_main_memory_digest(void)
{
  u64 h = 1469598103934665603ULL;
  for (u32 page = 0; page < 0x10000000; page += 4096)
  {
    if (!vm::check_addr(page, vm::page_readable, 4096))
      continue;
    const u8* p = vm::g_base_addr + page;
    for (u32 i = 0; i < 4096; i++)
    {
      h ^= p[i];
      h *= 1099511628211ULL;
    }
  }
  return h;
}

const uint8_t* chimera_rpcs3_tty(int64_t* size)
{
  if (g_tty)
  {
    g_tty.sync();
  }
  fs::file f(g_tty_path, fs::read);
  if (f)
  {
    const u64 total = f.size();
    if (total > g_tty_read)
    {
      f.seek(g_tty_read);
      std::vector<u8> more(total - g_tty_read);
      f.read(more.data(), more.size());
      g_tty_bytes.insert(g_tty_bytes.end(), more.begin(), more.end());
      g_tty_read = total;
    }
  }
  *size = static_cast<int64_t>(g_tty_bytes.size());
  return g_tty_bytes.data();
}

int chimera_rpcs3_vsync_numerator(void)
{
  return 60;
}

int chimera_rpcs3_vsync_denominator(void)
{
  return 1;
}

uint64_t chimera_rpcs3_machine_time_ns(void)
{
  return vsched_now_ns();
}

int chimera_rpcs3_thread_count(void)
{
  return vsched_thread_count();
}

void chimera_rpcs3_set_port(int port, int present)
{
  if (port >= 0 && port < PORTS)
    g_port_present[port] = present != 0;
}

int chimera_rpcs3_port_present(int port)
{
  return port >= 0 && port < PORTS && g_port_present[port];
}

void chimera_rpcs3_set_button(int port, int index, int state)
{
  if (port >= 0 && port < PORTS && index >= 0 && index < BUTTONS)
    g_button[port][index] = state != 0;
}

void chimera_rpcs3_set_axis(int port, int index, int value)
{
  if (port >= 0 && port < PORTS && index >= 0 && index < AXES)
    g_axis[port][index] = static_cast<u8>(std::clamp(value, 0, 255));
}

int chimera_rpcs3_input_was_read(void)
{
  return g_input_read ? 1 : 0;
}

const uint32_t* chimera_rpcs3_video(int* w, int* h)
{
  *w = g_video_w;
  *h = g_video_h;
  return g_video.data();
}

const int16_t* chimera_rpcs3_audio(int* frames)
{
  *frames = static_cast<int>(g_audio_frame.size() / 2);
  return g_audio_frame.data();
}

const char* chimera_rpcs3_firmware_version(void)
{
  return g_firmware_version.c_str();
}

int chimera_rpcs3_is_running(void)
{
  return Emu.IsRunning() ? 1 : 0;
}

// Debugging: the guest's own PPU code, disassembled, to stderr. A thread that
// is not parked in an lv2 wait but spinning is polling something, and the only
// place that says what is the loop itself.
void chimera_rpcs3_disasm(uint32_t addr, int count)
{
  PPUDisAsm dis(cpu_disasm_mode::normal, vm::g_sudo_addr);
  for (int i = 0; i < count; i++)
  {
    const u32 pc = addr + i * 4;
    if (!vm::check_addr(pc, vm::page_readable, 4))
    {
      fprintf(stderr, "  %08x: unmapped\n", pc);
      continue;
    }
    dis.disasm(pc);
    fprintf(stderr, "  %08x: %08x  %s\n", pc, +*vm::get_super_ptr<const be_t<u32>>(pc), dis.last_opcode.c_str());
    dis.last_opcode.clear();
  }
  fflush(stderr);
}

// Debugging: an SPU's local store, disassembled (index = the SPU's position in
// idm order, the one the thread dump lists), and dumped raw to a file so a
// loop can be read offline. A worker that never goes idle explains itself
// only in its own code: what it polls, what it reads the time from, and what
// it would have to see to leave.
void chimera_rpcs3_spu_disasm(int index, uint32_t addr, int count)
{
  int i = 0;
  idm::select<named_thread<spu_thread>>([&](u32 id, spu_thread& t)
  {
    if (i++ != index)
      return;
    fprintf(stderr, "== SPU %08x local store at %05x (%d)\n", id, addr, count);
    SPUDisAsm dis(cpu_disasm_mode::normal, t.ls);
    for (int k = 0; k < count; k++)
    {
      const u32 at = (addr + k * 4) & 0x3fffc;
      dis.disasm(at);
      fprintf(stderr, "  %05x: %08x  %s\n", at, +*reinterpret_cast<const be_t<u32>*>(t.ls + at), dis.last_opcode.c_str());
      dis.last_opcode.clear();
    }
  });
  fflush(stderr);
}

void chimera_rpcs3_spu_ls_dump(const char* dir)
{
  idm::select<named_thread<spu_thread>>([&](u32 id, spu_thread& t)
  {
    const std::string path = std::string(dir) + "/spu-" + fmt::format("%08x", id) + ".ls";
    if (FILE* f = fopen(path.c_str(), "wb"))
    {
      fwrite(t.ls, 1, 0x40000, f);
      fclose(f);
    }
  });
}

// Debugging: guest memory as big-endian words. A spinning thread polls an
// address, and the address is usually a field of an object a register points
// at, so one level of indirection is allowed: "@ADDR+OFF" reads the word at
// ADDR and dumps from there plus OFF.
void chimera_rpcs3_peek(uint32_t addr, int32_t offset, int count, int deref)
{
  u32 base = addr;
  if (deref)
  {
    if (!vm::check_addr(addr, vm::page_readable, 4))
    {
      fprintf(stderr, "  %08x: unmapped (cannot dereference)\n", addr);
      return;
    }
    base = *vm::get_super_ptr<const be_t<u32>>(addr);
    fprintf(stderr, "  [%08x] = %08x\n", addr, base);
  }
  base += offset;
  for (int i = 0; i < count; i++)
  {
    const u32 at = base + i * 4;
    if (!vm::check_addr(at, vm::page_readable, 4))
      fprintf(stderr, "  %08x: unmapped\n", at);
    else
      fprintf(stderr, "  %08x: %08x\n", at, +*vm::get_super_ptr<const be_t<u32>>(at));
  }
  fflush(stderr);
}

// Debugging: every CPU thread, where it is and what it last called, to
// stderr. For a machine that has gone quiet: a PPU parked in an lv2 wait
// names the HLE function it is parked in, which is usually the whole answer.
void chimera_rpcs3_debug_threads(void)
{
  fprintf(stderr, "== machine: status=%d time=%lluus vsched=%d threads switches=%llu\n",
          static_cast<int>(Emu.GetStatus(false)), (unsigned long long)(vsched_now_ns() / 1000),
          vsched_thread_count(), (unsigned long long)vsched_switch_count());
  // The RSX: where its FIFO is and what it is sitting on. A machine whose
  // picture has stopped is often a pushbuffer the RSX has not finished, and
  // put != get says so at a glance.
  if (const auto render = rsx::get_current_renderer(); render && render->dma_address)
  {
    const auto& dma = *vm::_ptr<RsxDmaControl>(render->dma_address);
    const u32 get_pos = dma.get.load();
    fprintf(stderr, "  RSX put=%08x get=%08x ref=%u state=%08x idle=%d cmd=%08x args_left=%u"
                    " fifo_pos=%08x label_addr=%08x async_flip=%u\n",
            u32{dma.put.load()}, get_pos, u32{dma.ref.load()}, static_cast<u32>(render->state.load()),
            render->is_fifo_idle() ? 1 : 0,
            render->fifo_ctrl ? render->fifo_ctrl->last_cmd() : 0u,
            render->fifo_ctrl ? render->fifo_ctrl->get_remaining_args_count() : 0u,
            render->fifo_ctrl ? render->fifo_ctrl->get_pos() : 0u,
            render->label_addr,
            static_cast<u32>(render->async_flip_requested.load()));
    // the command words the RSX is standing on, in the IO-mapped pushbuffer
    for (int i = -2; i <= 5; i++)
    {
      const u32 off = get_pos + i * 4;
      const u32 ea = render->iomap_table.ea[off >> 20] == umax ? umax : render->iomap_table.get_addr(off);
      if (ea == umax || !vm::check_addr(ea, vm::page_readable, 4))
        fprintf(stderr, "    fifo %08x: unmapped\n", off);
      else
        fprintf(stderr, "    fifo %08x (ea %08x): %08x%s\n", off, ea,
                +*vm::get_super_ptr<const be_t<u32>>(ea), i == 0 ? "  <== get" : "");
    }
  }
  idm::select<named_thread<ppu_thread>>([](u32 id, ppu_thread& p)
  {
    const auto name = p.ppu_tname.load();
    fprintf(stderr, "  PPU %08x cia=%08x state=%08x prio=%d in=%s last=%s name=%s\n",
            id, p.cia, static_cast<u32>(p.state.load()), static_cast<int>(p.prio.load().prio),
            p.current_function ? p.current_function : "-",
            p.last_function ? p.last_function : "-",
            name ? name->c_str() : "-");
    const std::string stack = p.dump_callstack();
    if (!stack.empty())
      fprintf(stderr, "%s\n", stack.c_str());
  });
  idm::select<named_thread<spu_thread>>([](u32 id, spu_thread& t)
  {
    const auto ev = t.ch_events.load();
    fprintf(stderr, "  SPU %08x pc=%05x state=%08x status=%08x inbox=%u outbox=%u"
                    " tagmask=%08x tagstat=%u tagupd=%u mfcq=%u barrier=%08x fence=%08x"
                    " events=%08x mask=%08x waiting=%u snr1=%u snr2=%u stallmask=%08x\n",
            id, t.pc, static_cast<u32>(t.state.load()), t.status_npc.load().status,
            t.ch_in_mbox.get_count(), t.ch_out_mbox.get_count(),
            t.ch_tag_mask, t.ch_tag_stat.get_count(), t.ch_tag_upd,
            t.mfc_size, t.mfc_barrier, t.mfc_fence,
            static_cast<u32>(ev.events), static_cast<u32>(ev.mask), static_cast<u32>(ev.waiting),
            t.ch_snr1.get_count(), t.ch_snr2.get_count(), t.ch_stall_mask);
    // the instructions around where it is parked, disassembled: an SPU that is
    // not moving is almost always sitting on a channel read, and the opcode
    // names which one; the ones before it say what it did last
    SPUDisAsm dis(cpu_disasm_mode::normal, t.ls);
    for (int k = -8; k <= 3; k++)
    {
      const u32 at = (t.pc + k * 4) & 0x3fffc;
      dis.disasm(at);
      fprintf(stderr, "    ls %05x: %08x  %s%s\n", at, +*reinterpret_cast<const be_t<u32>*>(t.ls + at),
              dis.last_opcode.c_str(), k == 0 ? "  <== pc" : "");
      dis.last_opcode.clear();
    }
  });
  fflush(stderr);
}

// Debugging: where every PPU thread is, to stderr.
void chimera_rpcs3_debug_ppu(void)
{
  fprintf(stderr, "emu state=%d time=%llu threads=%d switches=%llu\n", static_cast<int>(Emu.GetStatus(false)), (unsigned long long)vsched_now_ns(), vsched_thread_count(), (unsigned long long)vsched_switch_count());
  idm::select<named_thread<ppu_thread>>([](u32 id, ppu_thread& p)
  {
    fprintf(stderr, "PPU id=%x cia=%08x lr=%llx state=%x gpr:", id, p.cia, (unsigned long long)p.lr, static_cast<u32>(p.state.load()));
    for (int i = 0; i < 32; i++)
      fprintf(stderr, " r%d=%llx", i, (unsigned long long)p.gpr[i]);
    fprintf(stderr, "\n");
  });
}

}  // extern "C"

extern "C" void chimera_rpcs3_set_renderer(const char* name)
{
  s_renderer_opengl = name && (strcmp(name, "opengl-hw") == 0 || strcmp(name, "opengl") == 0);
  s_renderer_vulkan = name && strcmp(name, "vulkan-hw") == 0;
}

// Whether the renderer the project asked for can run at all. 'vulkan-hw' has
// nothing to fall back on: without a Vulkan device the project does not
// start, and this is why (wbx-entry.cpp puts it in front of the user). A
// precompile session draws nothing and the frontend starts it with no GPU,
// so it is never refused: it runs on the null renderer (chimera#513).
extern "C" const char* chimera_rpcs3_renderer_refusal(void)
{
  if (s_precompile_count > 0)
    return nullptr;
  if (s_renderer_vulkan && !(chimera_rpcs3_vulkan_bridge_present && chimera_rpcs3_vulkan_bridge_present()))
    return "error.no_vulkan";  // a key of languages/en.json
  return nullptr;
}

extern "C" const char* chimera_rpcs3_suggest(const char* game_path)
{
  // {"title_id": ..., "values": {setting: value, ...}, "note": "..."}: the
  // wiki's recommendations as this core's settings, and the sentence that
  // says where they come from - or that the game is not there, in which case
  // "values" is empty and every setting stays as it was
  static std::string out;
  std::string why_none;
  const std::string tid = title_id_of(game_path, why_none);
  const chimera_wiki_entry* w = tid.empty() ? nullptr : chimera_wiki_find(tid.c_str());
  out = "{\"title_id\":" + json_string(tid) + ",\"values\":" + (w && *w->values ? std::string(w->values) : std::string("{}")) +
        ",\"note\":" + json_string(wiki_note(tid, why_none)) + "}";
  return out.c_str();
}

extern "C" const char* chimera_rpcs3_option_name(int index)
{
  // the translated ones first, then every one-node setting
  static const char* const translated[] = {"zcullAccuracy", "anisotropicFilter", "delayOddMfcCommands", "firmwareLibraries"};
  const int n = static_cast<int>(sizeof translated / sizeof translated[0]);
  if (index < 0)
    return nullptr;
  if (index < n)
    return translated[index];
  static const std::vector<option_node> nodes = option_nodes();
  return static_cast<size_t>(index - n) < nodes.size() ? nodes[index - n].name : nullptr;
}

extern "C" void chimera_rpcs3_set_option(const char* name, const char* value)
{
  if (!name || !value)
    return;
  for (auto& [n, v] : s_options)
    if (n == name)
    {
      v = value;
      return;
    }
  s_options.emplace_back(name, value);
}

extern "C" void chimera_rpcs3_set_read_color_buffers(int on)
{
  s_read_color_buffers = on != 0;
}

extern "C" void chimera_rpcs3_set_write_color_buffers(int on)
{
  s_write_color_buffers = on != 0;
}

extern "C" int chimera_rpcs3_gpu_active(void)
{
  return s_gpu ? 1 : 0;
}

// ---- pages the RSX reads through the ones it locked ----
// Upstream, the RSX thread reads and writes guest memory through the super
// pointer: a second mapping of the same memory that no page protection
// reaches, so the texture cache can lock a section (no access, so that a CPU
// write is seen) and still read it back itself while holding its own mutex.
// This core has one mapping (patch 0007), so that read faults - on the RSX
// thread, inside the cache - and the handler would take the cache's mutex,
// which this very thread holds: the RSX waits on itself for good. Oblivion's
// third frame with writeColorBuffers on (a surface loading its contents from
// memory during a texture search, under the cache's reader lock); Arcana
// Heart 3's libresc copy (patch 0027) was the same deadlock one level down.
// So a fault the RSX takes while it is inside its cache is served the way
// the super pointer would have served the access: the page is opened (rw),
// the access retried, and the page put back to what the emulator believes it
// is - the last protection it asked for, noted by memory_protect - before any
// other thread runs. The scheduler is cooperative, so that moment is exact:
// the RSX giving the machine away (vsched's leave hook). Nothing else can
// touch the page in between, and the cache's belief is never wrong. (Sooner
// when the list of open pages is full: see open_window.)
// The same holds for any thread already inside the renderer's own fault
// handler: with Vulkan the thread whose access faulted copies the texture
// back to memory itself (VKGSRender::on_access_violation), under the cache's
// writer lock, and the copy reads pages the cache locked. Vanquish's first
// such copy, after the PlatinumGames logo, faulted again in there and waited
// on that lock for good: the game stopped and the picture stayed black
// (chimera#363).
namespace
{
  // what the emulator last asked for each page of the guest's 4 GiB view:
  // 0 = never asked (rw), else utils::protection + 1
  uint8_t s_page_belief[1u << 20];
  bool s_noting = true;  // false while a window opens or closes a page itself
  constexpr u32 window_run = 256;  // pages a window opens at most
  // the pages to put back. 64 MiB of them: a game that writes its colour and
  // depth buffers to memory has the RSX read several 720p surfaces in one go
  // (Soulcalibur V: 14 MiB and counting when a list of 4096 was full)
  u32 s_window_pages[16384];
  // which pages a window holds open right now. The list above cannot say: a
  // page stays on it, to be put back, after the emulator has locked it again
  uint8_t s_page_open[1u << 20];
  unsigned s_window_count = 0;
  uint64_t s_windows_opened = 0;

  void protect_pages(u32 page, u32 count, utils::protection prot)
  {
    s_noting = false;
    utils::memory_protect(vm::g_base_addr + page * 4096ull, count * 4096ull, prot);
    s_noting = true;
  }

  utils::protection believed(u32 page)
  {
    return s_page_belief[page] ? static_cast<utils::protection>(s_page_belief[page] - 1) : utils::protection::rw;
  }

  // the windows are runs of pages; a run is put back in one call per belief
  void close_windows()
  {
    for (unsigned i = 0; i < s_window_count;)
    {
      const u32 first = s_window_pages[i];
      const uint8_t belief = s_page_belief[first];
      unsigned n = 1;
      while (i + n < s_window_count && s_window_pages[i + n] == first + n && s_page_belief[first + n] == belief)
        n++;
      protect_pages(first, n, believed(first));
      memset(&s_page_open[first], 0, n);
      i += n;
    }
    s_window_count = 0;
  }

  void make_room(u32 runs)
  {
    if (s_window_count + runs * window_run > std::size(s_window_pages))
      close_windows();
  }

  // The faulting page, and the run of pages after it the emulator asked the
  // same thing of (a locked section is one such run): a surface loads whole,
  // and one fault per page would be a thousand for a 720p buffer.
  void open_window(u32 page)
  {
    static bool hooked = false;
    if (!hooked)
    {
      vsched_set_leave_hook(close_windows);
      hooked = true;
    }
    // No room for a whole run: what is open is put back now rather than when
    // the RSX gives the machine away, which is only sooner. A run cut short by
    // the end of the list is how a full list opened NOTHING, and the access
    // faulted again for good (chimera#213).
    make_room(1);
    const uint8_t belief = s_page_belief[page];
    u32 n = 0;
    while (n < window_run && page + n < (1u << 20) && s_page_belief[page + n] == belief && s_window_count < std::size(s_window_pages))
    {
      if (!s_page_open[page + n])
        s_window_pages[s_window_count++] = page + n;
      n++;
    }
    protect_pages(page, n, utils::protection::rw);
    memset(&s_page_open[page], 1, n);
    s_windows_opened++;
  }
}

extern "C" void chimera_rpcs3_note_protect(const void* pointer, usz size, int prot)
{
  if (!s_noting)
    return;
  const uint64_t base = reinterpret_cast<uint64_t>(vm::g_base_addr);
  const uint64_t p = reinterpret_cast<uint64_t>(pointer);
  if (p < base || p - base >= 0x1'0000'0000ull)
    return;
  const uint64_t first = (p - base) / 4096;
  const uint64_t last = std::min<uint64_t>((p - base + size - 1) / 4096, (1u << 20) - 1);
  memset(&s_page_belief[first], static_cast<uint8_t>(prot + 1), last - first + 1);
  if (s_window_count)
    memset(&s_page_open[first], 0, last - first + 1);
}

// The surface cache reads its memory tags through the super pointer, which
// upstream never faults; here it is the guest view (patch 0007), and a tag on
// a page the RSX locked faulted into the access-violation handler OUTSIDE the
// texture cache - which invalidated cache sections, releasing surface
// references while the surface cache was walking its own targets. Dengeki
// Bunko freed a render target twice for it (chimera#128). The read gets the
// window a fault inside the cache gets, before it happens.
extern "C" void chimera_rpcs3_super_access(u32 address, u32 length)
{
  if (!length)
    return;
  const u32 first = address / 4096;
  const u32 last = static_cast<u32>((static_cast<u64>(address) + length - 1) / 4096);
  // room for all of it first: making room for the second page of a read must
  // not put the first one back
  make_room(last - first + 1);
  for (u32 page = first; page <= last && page < (1u << 20); page++)
  {
    if (believed(page) != utils::protection::rw && !s_page_open[page])
      open_window(page);
  }
}

extern "C" uint64_t chimera_rpcs3_window_count(void)
{
  return s_windows_opened;
}

// The windows without a renderer: `pages` pages of guest memory locked the way
// the texture cache locks a section, then each read through a window - opened
// the way a fault inside the cache opens one, and then again the way the
// surface cache reads a tag, the window asked for before the read. More pages
// than the list of open windows holds is the point: Soulcalibur V with its
// colour and depth buffers written to memory filled a list of 4096 in one go
// of the RSX, and the next window opened nothing (chimera#213). Then two
// things a window must not get wrong either: a page the emulator locks AGAIN
// while its window is open is locked, whatever the list says; and a read that
// straddles two pages has both of them, with the list one run short of full
// when it asks.
//
// Returns the reads that came back right (twice `pages`, and 2, when all is
// well), or a negative number saying what went wrong; a window that fails to
// open is a fault nobody serves, and the run dies of it. Diagnostic: nothing
// in a normal run calls it.
extern "C" int64_t chimera_rpcs3_window_probe(u32 pages)
{
  const u32 room = static_cast<u32>(std::size(s_window_pages));
  if (!g_booted || pages < room + 2)
    return -1;
  const u32 size = utils::align<u32>(pages * 4096, 0x10000);
  const u32 addr = vm::alloc(size, vm::main);
  if (!addr)
    return -2;
  u8* const base = vm::g_base_addr + addr;
  const auto mark = [](u32 i) { return static_cast<u8>(i * 7 + 1); };
  const auto reads = [&](u32 i) { return *static_cast<volatile u8*>(base + i * 4096ull) == mark(i); };
  for (u32 i = 0; i < pages; i++)
    base[i * 4096ull] = mark(i);
  utils::memory_protect(base, pages * 4096ull, utils::protection::no);
  int64_t good = 0;
  for (u32 i = 0; i < pages; i++)
  {
    if (!s_page_open[addr / 4096 + i])
      open_window(addr / 4096 + i);
    good += reads(i);
  }
  close_windows();
  for (u32 i = 0; i < pages; i++)
  {
    chimera_rpcs3_super_access(addr + i * 4096, 8);
    good += reads(i);
  }
  // locked again under an open window
  utils::memory_protect(base + (pages - 1) * 4096ull, 4096, utils::protection::no);
  chimera_rpcs3_super_access(addr + (pages - 1) * 4096, 8);
  good += reads(pages - 1);
  // eight bytes over the boundary of two pages locked differently, so that
  // they are two windows, asked for with room in the list for one and a bit
  close_windows();
  utils::memory_protect(base, pages * 4096ull, utils::protection::no);
  utils::memory_protect(base + 4096, 4096, utils::protection::ro);
  for (u32 i = 2; i < 2 + room - 256; i += 256)
    chimera_rpcs3_super_access(addr + i * 4096, 8);
  chimera_rpcs3_super_access(addr + 4092, 8);
  good += *static_cast<volatile u8*>(base + 4092) == 0 && reads(1);
  utils::memory_protect(base, pages * 4096ull, utils::protection::rw);
  close_windows();
  vm::dealloc(addr, vm::main);
  return good;
}

// A game's own data install, in miniature and without the game: read a file off
// the mounted disc and write it to the console's hard disk in 64 KiB chunks,
// which is the loop an installer runs and the only thing about an installer the
// memory filesystem can see. What it costs the machine is then in the figures
// above: a file whose bytes are the disc's is held as a reference to the disc
// and costs nothing.
//
// `flags`: 1 reads the image AS IT LIES rather than as the console reads it,
// which is the point of the thing - it is how the mechanism is watched failing,
// because an encrypted disc's bytes then match nothing and every one of them is
// kept. 2 skips the copy and only reads back what a previous call wrote, which
// is how the question is asked of a machine that has been through a savestate
// and another PROCESS: the state carries the reference, and the handle the host
// had open on the image does not survive with it.
//
// Returns the bytes copied, or a negative number saying what went wrong.
// Diagnostic: nothing in a normal run calls it.
extern "C" int64_t chimera_rpcs3_disc_copy_probe(const char* disc_rel, int flags)
{
  if (!g_booted)
    return -1;
  const bool verify_only = (flags & 2) != 0;
  if (!verify_only && !g_disc_image_rel.empty())
    chimera::memfs_set_disc_decryption(g_disc_image_rel, (flags & 1) == 0);
  chimera::memfs_mirror_reset();
  const std::string src = vfs::get(std::string("/dev_bdvd/") + disc_rel);
  if (src.empty())
    return -2;
  fs::file in(src);
  if (!in)
    return -3;
  const std::string dir = vfs::get("/dev_hdd0/game/CHIMERAPROBE/");
  fs::create_path(dir);
  int64_t total = 0;
  if (verify_only)
  {
    fs::stat_t st{};
    if (!fs::get_stat(dir + "copy.bin", st) || st.size == 0)
      return -9;
    total = static_cast<int64_t>(st.size);
  }
  else
  {
    fs::file out(dir + "copy.bin", fs::rewrite);
    if (!out)
      return -4;
    std::vector<uint8_t> buf(64 * 1024);
    for (;;)
    {
      const uint64_t got = in.read(buf.data(), buf.size());
      if (got == 0)
        break;
      if (out.write(buf.data(), got) != got)
        return -5;
      total += static_cast<int64_t>(got);
    }
  }
  // And then READ IT BACK. A file held as a reference to the disc has no bytes
  // of its own, so what the machine gets when it opens it comes back out of the
  // image - and a mirror that answered with anything but what was written would
  // be a corruption nothing else here would catch. Compared against the disc,
  // in a second pass, through the same two paths the game uses.
  std::vector<uint8_t> buf(64 * 1024);
  fs::file back(dir + "copy.bin");
  fs::file again(src);
  if (!back || !again || static_cast<int64_t>(back.size()) != total)
    return -6;
  std::vector<uint8_t> want(64 * 1024);
  for (int64_t at = 0; at < total;)
  {
    const uint64_t got = back.read(buf.data(), buf.size());
    if (got == 0 || again.read(want.data(), got) != got)
      return -7;
    if (std::memcmp(buf.data(), want.data(), static_cast<size_t>(got)) != 0)
      return -8;
    at += static_cast<int64_t>(got);
  }
  return total;
}

// A file on the console's own disk, read back the way the machine reads it:
// the console path through rpcs3's VFS and fs::file, which is the memory
// filesystem underneath. Returns its size, or -1 when the console has no such
// file, and leaves a 64-bit FNV-1a hash of its bytes in *hash, so a test can
// tell the file is the one it handed over without anything printing the
// bytes (a licence is a secret). Diagnostic: nothing in a normal run calls it.
extern "C" int64_t chimera_rpcs3_hdd_file_probe(const char* console_path, uint64_t* hash)
{
  *hash = 0;
  if (!g_booted || !console_path)
    return -2;
  const std::string path = vfs::get(console_path);
  if (path.empty() || !fs::is_file(path))
    return -1;
  fs::file in(path);
  if (!in)
    return -1;
  uint64_t h = 0xcbf29ce484222325ull;
  int64_t total = 0;
  std::vector<uint8_t> buf(64 * 1024);
  for (;;)
  {
    const uint64_t got = in.read(buf.data(), buf.size());
    if (got == 0)
      break;
    for (uint64_t i = 0; i < got; i++)
      h = (h ^ buf[i]) * 0x100000001b3ull;
    total += static_cast<int64_t>(got);
  }
  *hash = h;
  return total;
}

extern "C" uint64_t chimera_rpcs3_memfs_stat(int which)
{
  const chimera::memfs_mirror_stats s = chimera::memfs_mirror_report();
  switch (which)
  {
  case 0: return chimera::memfs_bytes();
  case 1: return s.mirrors;
  case 2: return s.heldBytes;
  case 3: return s.copiedBytes;
  case 4: return s.decryptedBytes;
  default: return 0;
  }
}

// A fault on a guest page: the renderer's caches protect pages of guest memory
// to learn of CPU writes, and this is how they learn. Natively the runner's
// SIGSEGV handler calls it; in the sandbox miniBox does (GuestFaultHandler).
// Mirrors the renderer part of RPCS3's own handle_access_violation.
static uint64_t g_faults_served;
// how many of the renderer's fault handlers this thread is inside (above)
static thread_local int t_in_renderer_handler = 0;

extern "C" uint64_t chimera_rpcs3_fault_count(void)
{
  return g_faults_served;
}

// Counted in the RSX thread itself (patch 0047): a frame is ended once for
// every flip, and a held flip must not end it again on every retry.
extern u64 g_chimera_rsx_frame_ends;
extern u64 g_chimera_rsx_flips;

extern "C" uint64_t chimera_rpcs3_frame_ends(void)
{
  return g_chimera_rsx_frame_ends;
}

extern "C" uint64_t chimera_rpcs3_flips(void)
{
  return g_chimera_rsx_flips;
}

extern "C" int chimera_rpcs3_on_fault(uint64_t addr, int is_write)
{
  // A fault the renderer declines kills the machine, and the reason is the
  // whole diagnosis. Say it, for the first few, whatever the log settings.
  static int s_declines = 0;
  const auto decline = [&](const char* why) -> int
  {
    if (s_declines++ < 8)
    {
      // write(2), not stdio: this runs inside the HOST's fault handler, where
      // musl's file lock reads a thread pointer that is not the guest's.
      char b[256]; int n = 0;
      for (const char *p = "chimera fault: declined 0x"; *p; p++) b[n++] = *p;
      for (int sh = 60; sh >= 0; sh -= 4) b[n++] = "0123456789abcdef"[(addr >> sh) & 0xf];
      for (const char *p = is_write ? " (write): " : " (read): "; *p; p++) b[n++] = *p;
      for (const char *p = why; *p && n < 250; p++) b[n++] = *p;
      b[n++] = '\n';
      ssize_t ig = write(2, b, n); (void)ig;
    }
    return 0;
  };

  const uint64_t base = reinterpret_cast<uint64_t>(vm::g_base_addr);
  if (addr < base || addr - base >= 0x1'0000'0000ull)
    return decline("outside the guest's 4 GiB view");
  const u32 vaddr = static_cast<u32>(addr - base);
  if (!rsx::g_access_violation_handler)
    return decline("the renderer has installed no handler");
  if (!vm::check_addr(vaddr))
    return decline("the machine says that address is not mapped");
  if (const auto rsx = rsx::get_current_renderer(); rsx && (rsx->is_current_thread() || t_in_renderer_handler > 0) && rsx->chimera_texture_cache_busy() && believed(vaddr / 4096) != utils::protection::rw)
  {
    // the RSX inside its own cache, or a thread inside the renderer's
    // handler, on a page the emulator itself locked: the super pointer's
    // access, see above
    open_window(vaddr / 4096);
    return 1;
  }
  const auto cpu = get_current_cpu_thread();
  bool state_changed = false;
  if (cpu)
    state_changed = vm::temporary_unlock(*cpu);
  t_in_renderer_handler++;
  const bool handled = rsx::g_access_violation_handler(vaddr, is_write != 0);
  t_in_renderer_handler--;
  if (state_changed && (cpu->state += cpu_flag::temp, cpu->test_stopped()))
  {
    // the thread was asked to stop while it was away; nothing more to do here
  }
  if (handled)
    g_faults_served++;
  else
    decline("the renderer's caches do not own that page");
  return handled ? 1 : 0;
}

extern "C" void chimera_rpcs3_set_spu_decoder(const char* name)
{
  snprintf(s_spu_decoder, sizeof s_spu_decoder, "%s", name && !strcmp(name, "interpreter") ? "interpreter" : "asmjit");
}

extern "C" void chimera_rpcs3_set_ppu_decoder(const char* name)
{
  snprintf(s_ppu_decoder, sizeof s_ppu_decoder, "%s", name && !strcmp(name, "llvm") ? "llvm" : "interpreter");
}

// ---- the compile cache: the host keeps compiled objects between sessions ----
// (cache-bridge.h). Never machine state: an object is a pure function of the
// module, this package and the target CPU, so a warm run is a cold run minus
// the compile.
static chimera_cache_bridge_fn g_cache_bridge;
static uint64_t g_cache_fetched, g_cache_stored;

extern "C" void chimera_rpcs3_install_cache_bridge(uint64_t addr)
{
  g_cache_bridge = reinterpret_cast<chimera_cache_bridge_fn>(static_cast<uintptr_t>(addr));
}

extern "C" uint64_t chimera_rpcs3_cache_fetched(void)
{
  return g_cache_fetched;
}

extern "C" uint64_t chimera_rpcs3_cache_stored(void)
{
  return g_cache_stored;
}

// the name the host sees: the path under the emulator's cache directory
static std::string cache_key(const std::string& path)
{
  const std::string prefix = chimera::memfs_root + "/cache/";
  if (path.compare(0, prefix.size(), prefix) != 0)
    return {};
  return path.substr(prefix.size());
}

void Chimera_CacheFetch(const std::string& path)
{
  if (!g_cache_bridge)
    return;
  const std::string key = cache_key(path);
  if (key.empty() || fs::is_file(path))
    return;
  CacheFetchArgs args{};
  args.name = reinterpret_cast<uint64_t>(key.data());
  args.name_len = key.size();
  const uint64_t size = g_cache_bridge(CACHE_OP_FETCH, reinterpret_cast<uint64_t>(&args), 0, 0, 0, 0);
  if (!size)
    return;
  std::vector<u8> data(size);
  args.dst = reinterpret_cast<uint64_t>(data.data());
  args.cap = size;
  if (g_cache_bridge(CACHE_OP_FETCH, reinterpret_cast<uint64_t>(&args), 0, 0, 0, 0) != size)
    return;
  chimera::memfs_put(std::string("cache/") + key, data.data(), data.size());
  g_cache_fetched++;
}

void Chimera_CacheStore(const std::string& path)
{
  if (!g_cache_bridge)
    return;
  const std::string key = cache_key(path);
  if (key.empty())
    return;
  fs::file f(path, fs::read);
  if (!f)
    return;
  const std::vector<u8> data = f.to_vector<u8>();
  if (data.empty())
    return;
  CacheStoreArgs args{};
  args.name = reinterpret_cast<uint64_t>(key.data());
  args.name_len = key.size();
  args.data = reinterpret_cast<uint64_t>(data.data());
  args.size = data.size();
  if (g_cache_bridge(CACHE_OP_STORE, reinterpret_cast<uint64_t>(&args), 0, 0, 0, 0))
    g_cache_stored++;
}

// ---- precompile sessions -------------------------------------------------
extern "C" void chimera_rpcs3_set_precompile(int index, int count, int firmware_too)
{
  s_precompile_index = index;
  s_precompile_count = count;
  s_precompile_firmware = firmware_too != 0;
}

extern "C" int chimera_rpcs3_precompile_done(void)
{
  return s_precompile_done ? 1 : 0;
}

// What a session reports is work to do, counted the same way in every session:
// a file of the sweep, and a part of a module found outside the sweep (a big
// game's executable is hundreds of parts and minutes of work, which a bar of
// modules would show as nothing). The total is the game's - every session
// counts all of it - and what is done is this session's own share, so the
// shares of all the sessions add up to the total (Chimera issue 618: the
// count used to take a shared module once per session as done and once as
// total, and a session's files twice).
// The total grows as the session finds more (the sweep's files are counted
// when the sweep starts, after the executable's parts), and a frontend takes
// the biggest it was told.
// Said from INSIDE the machine, as it happens: a compiling thread holds the
// scheduler for a whole module, so a frontend polling between frames sees the
// numbers jump at the end. Printed on change instead, this arrives live.
void chimera_precompile_changed()
{
  if (s_precompile_count <= 0)
    return;
  static std::atomic<u64> s_last{~0ull};
  const u32 done = __atomic_load_n(&g_chimera_precompile_done, __ATOMIC_RELAXED);
  const u32 total = __atomic_load_n(&g_chimera_precompile_total, __ATOMIC_RELAXED);
  const u64 now = (static_cast<u64>(done) << 32) | total;
  if (s_last.exchange(now) == now)
    return;
  // Through the cache bridge, which is the host's own code: a compiling thread
  // holds the scheduler for a whole module, so nobody can ask meanwhile, and
  // what this machine writes to its own streams is its own business.
  if (g_cache_bridge)
    g_cache_bridge(CACHE_OP_PROGRESS, done, total, 0, 0, 0);
  else
    fprintf(stderr, "Precompiled %u/%u modules\n", done, total);
}

// work found (total) and work finished (done); called by several threads
void chimera_precompile_add(u32 total, u32 done)
{
  if (total)
    __atomic_fetch_add(&g_chimera_precompile_total, total, __ATOMIC_RELAXED);
  if (done)
    __atomic_fetch_add(&g_chimera_precompile_done, done, __ATOMIC_RELAXED);
  chimera_precompile_changed();
}

// A part of a module, by its object's name, counted once however many times
// the session initialises its module (the main module is also in the list of
// loaded modules): finished false asks "is this the first time I see it?",
// true asks "is this the first time it is counted as done?"
bool chimera_precompile_part(const std::string& name, bool finished)
{
  static std::mutex s_mutex;
  static std::unordered_set<std::string> s_seen, s_finished;
  std::lock_guard lock(s_mutex);
  return (finished ? s_finished : s_seen).insert(name).second;
}

extern "C" void chimera_rpcs3_precompile_progress(uint32_t* done, uint32_t* total)
{
  *done = __atomic_load_n(&g_chimera_precompile_done, __ATOMIC_RELAXED);
  *total = __atomic_load_n(&g_chimera_precompile_total, __ATOMIC_RELAXED);
}

// ---- Raw SPU MMIO, without a fault ----------------------------------------
//
// A Raw SPU shows its problem-state registers to the PPU as a window of memory
// at 0xE0000000 + index * 0x100000 + 0x40000. Upstream leaves that window
// UNMAPPED on purpose and services every access from inside its own SIGSEGV
// handler: it decodes the x64 instruction that faulted, performs the register
// access, and resumes with the instruction pointer moved past it.
//
// A sandboxed core cannot do that. The fault reaches the host, and the host's
// callback into the guest is told an address and a direction - it cannot
// rewrite the interrupted context, which is the whole trick. So the access is
// caught one level up instead, where the PPU makes it (vm::write and
// ppu_feed_data, patched), and never becomes a fault at all. The cost is one
// compare per guest memory access on the interpreter's path.
//
// Sizes: a register is four bytes and an access may not cross one, which is
// what upstream requires of the instruction it decodes. The value is the PPU's
// own, big-endian, and passes through unswapped - upstream's X64OP_*_BE cases,
// which are the ones a PowerPC load or store compiles to.
namespace {

constexpr bool raw_spu_is_mmio(u32 addr)
{
  return addr - RAW_SPU_BASE_ADDR < 6u * RAW_SPU_OFFSET
      && (addr % RAW_SPU_OFFSET) >= RAW_SPU_PROB_OFFSET;
}

spu_thread *raw_spu_for(u32 addr)
{
  const u32 index = (addr - RAW_SPU_BASE_ADDR) / RAW_SPU_OFFSET;
  const auto thread = idm::get_unlocked<named_thread<spu_thread>>(spu_thread::find_raw_spu(index));
  return thread ? static_cast<spu_thread *>(thread.get()) : nullptr;
}

}  // namespace

extern "C" bool chimera_rpcs3_raw_spu_mmio(u32 addr)
{
  return raw_spu_is_mmio(addr);
}

// Returns false when nothing owns the address, which leaves the caller to do
// what it would have done - and the fault, if there is one, to be reported.
extern "C" bool chimera_rpcs3_raw_spu_read(u32 addr, u32 size, u64 *out)
{
  if (!raw_spu_is_mmio(addr) || size > 4 || addr % 4 + size > 4) return false;
  spu_thread *const thread = raw_spu_for(addr);
  if (!thread) return false;
  // A read of these registers is a POLL - the PPU is asking whether the SPU has
  // got anywhere yet - and on a cooperative scheduler a poll that never gives
  // way is a deadlock: the SPU it is waiting for is a thread that only runs
  // when someone else stops. Natively the SPU has a core of its own and the
  // loop simply spins until it sees the answer. Here the loop IS the yield
  // point, and this is the only place it can be taken.
  vsched_yield(0);
  u32 value = 0;
  if (!thread->read_reg(addr & -4, value)) return false;
  // the register is four bytes; a narrower read takes its high-order end,
  // because the PPU is big-endian and so is this window
  value >>= (4 - size - (addr % 4)) * 8;
  *out = size == 4 ? value : (value & ((1u << (size * 8)) - 1));
  return true;
}

extern "C" bool chimera_rpcs3_raw_spu_write(u32 addr, u32 size, u64 value)
{
  if (!raw_spu_is_mmio(addr) || size != 4 || addr % 4) return false;
  spu_thread *const thread = raw_spu_for(addr);
  if (!thread) return false;
  return thread->write_reg(addr, static_cast<u32>(value));
}
