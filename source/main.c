/* main.c
 *
 * Copyright (C) 2021 fgsfds, Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 *
 * 2.1.131 update: the game is no longer driven by NVEventAppMain. The Java
 * side used to own the main loop and pushed everything through JNI entry
 * points (GameNative.impl*); we replicate that loop here with a fake JNI
 * environment.
 */

#include "saltynx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "error.h"
#include "so_util.h"
#include "hooks.h"
#include "imports.h"
#include "jni_fake.h"
#include "movie_player.h"
#include "nx2_platform.h"

static size_t heap_newlib_size = 0;
static void *heap_so_base = NULL;
static size_t heap_so_limit = 0;

so_module cxx_mod;  // libc++_shared.so
so_module game_mod; // libGame.so

// provide replacement heap init function to separate newlib heap from the .so
void __libnx_initheap(void) {
  void *addr;
  size_t size = 0, fake_heap_size = 0;
  size_t mem_available = 0, mem_used = 0;

  if (envHasHeapOverride()) {
    addr = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();
  } else {
    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (mem_available > mem_used + 0x200000)
      size = (mem_available - mem_used - 0x200000) & ~0x1FFFFF;
    if (size == 0)
      size = 0x2000000 * 16;
    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc))
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
  }

  extern char *fake_heap_start;
  extern char *fake_heap_end;
  // Mesa's GPU memory (the window's buffers included) comes from this heap too:
  // it gets all but the .so load zone
  fake_heap_size  = size > (size_t)SO_ZONE_MB * 2 * 1024 * 1024 ? size - (size_t)SO_ZONE_MB * 1024 * 1024 : size / 2;
  heap_newlib_size = fake_heap_size;
  fake_heap_start = (char *)addr;
  fake_heap_end   = (char *)addr + fake_heap_size;

  heap_so_base = (char *)addr + fake_heap_size;
  heap_so_base = (void *)ALIGN_MEM((uintptr_t)heap_so_base, 0x1000); // align to page size
  heap_so_limit = (char *)addr + size - (char *)heap_so_base;
}

static void check_data(void) {
  // 2.1.131 ships its data inside the APK's assets folder with lowercase
  // names; the SD card is FAT/exFAT (case-insensitive) so lowercase
  // matches either capitalization
  const char *files[] = {
    SO_NAME,
    CXX_SO_NAME,
    "maxpaynesoundsv2.msf",
    "x_data.ras",
    "x_english.ras",
    "x_level1.ras",
    "x_level2.ras",
    "x_level3.ras",
    "data",
    "es2",
    // if this is missing, assets folder hasn't been merged in
    "es2/defaultpixel.txt",
  };
  struct stat st;
  const unsigned int numfiles = sizeof(files) / sizeof(*files);
  for (unsigned int i = 0; i < numfiles; ++i) {
    if (stat(files[i], &st) < 0) {
      fatal_error("Could not find\n%s.\nCheck your data files.", files[i]);
      break;
    }
  }
}

// older builds saved at the SD card root: move those saves next to the .nro
static void move_root_saves(void) {
  char from[0x200], to[0x200];
  char *names[256];
  int count = 0, profiles = 0;
  struct stat st;
  if (!nro_dir()[0])
    return;
  DIR *dir = opendir("/savegames");
  if (!dir)
    return;
  // list first: renaming while reading a folder can skip entries
  struct dirent *e;
  while ((e = readdir(dir)) && count < 256) {
    const size_t len = strlen(e->d_name);
    const int profile = !strncmp(e->d_name, "MaxProfile_", 11);
    if (profile || (len > 4 && !strcmp(e->d_name + len - 4, ".mps"))) {
      profiles += profile;
      names[count++] = strdup(e->d_name);
    }
  }
  closedir(dir);
  for (int i = 0; i < count; ++i) {
    snprintf(from, sizeof(from), "/savegames/%s", names[i]);
    snprintf(to, sizeof(to), "savegames/%s", names[i]);
    // never over a save made by a newer build
    if (stat(to, &st) < 0)
      rename(from, to);
    free(names[i]);
  }
  rmdir("/savegames");
  // a common name: only moved along with Max Payne's profiles
  if (profiles && stat("settings.bin", &st) < 0)
    rename("/settings.bin", "settings.bin");
  debugPrintf("%d saves found at the SD card root\n", count);
}

static void check_syscalls(void) {
#ifdef __SWITCH2__
  if (!nx2CanMapCode())
    fatal_error("Code mapping is unavailable.\nStart kaiHEN's Homebrew Menu by holding R while launching a game.");
#else
  if (!envIsSyscallHinted(0x77))
    fatal_error("svcMapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x78))
    fatal_error("svcUnmapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x73))
    fatal_error("svcSetProcessMemoryPermission is unavailable.");
  if (envGetOwnProcessHandle() == INVALID_HANDLE)
    fatal_error("Own process handle is unavailable.");
#endif
}

static void set_screen_size(int w, int h) {
#ifdef __SWITCH2__
  if (w <= 0 || h <= 0 || w > NX2_MAX_WIDTH || h > NX2_MAX_HEIGHT) {
    // auto; 1920x1080 handheld, the TV's resolution docked
    nx2ModeSize(&screen_width, &screen_height);
#else
  if (w <= 0 || h <= 0 || w > 1920 || h > 1080) {
    // auto; pick resolution based on docked mode
    if (appletGetOperationMode() == AppletOperationMode_Console) {
      screen_width = 1920;
      screen_height = 1080;
    } else {
      screen_width = 1280;
      screen_height = 720;
    }
#endif
  } else {
    screen_width = w;
    screen_height = h;
  }
  debugPrintf("screen mode: %dx%d\n", screen_width, screen_height);
}

// ---------------------------------------------------------------------------
// gamepad: input is now PUSHED into the game through JNI entry points.
// Android's Java InputHandler converts KeyEvent codes before calling native:
// BUTTON_A/B/X/Y -> 0/1/2/3, START/MODE -> 4, L1/R1 -> 6/7,
// THUMBL/THUMBR -> 12/13, BACK/MENU -> 14/15.
// ---------------------------------------------------------------------------

#define GPAD_BUTTON_A 0
#define GPAD_BUTTON_B 1
#define GPAD_BUTTON_X 2
#define GPAD_BUTTON_Y 3
#define GPAD_BUTTON_START 4
#define GPAD_BUTTON_L1 6
#define GPAD_BUTTON_R1 7
#define GPAD_BUTTON_THUMBL 12
#define GPAD_BUTTON_THUMBR 13
#define GPAD_BUTTON_BACK 14
#define GPAD_BUTTON_MENU 15

typedef struct {
  u64 hid;
  int button;
} PadMap;

// positional mapping (Switch B = bottom = Android BUTTON_A/native confirm)
static const PadMap pad_map[] = {
  { HidNpadButton_B, GPAD_BUTTON_A },
  { HidNpadButton_A, GPAD_BUTTON_B },
  { HidNpadButton_Y, GPAD_BUTTON_X },
  { HidNpadButton_X, GPAD_BUTTON_Y },
  { HidNpadButton_L, GPAD_BUTTON_L1 },
  { HidNpadButton_R, GPAD_BUTTON_R1 },
  { HidNpadButton_StickL, GPAD_BUTTON_THUMBL },
  { HidNpadButton_StickR, GPAD_BUTTON_THUMBR },
  { HidNpadButton_Plus, GPAD_BUTTON_START },
  { HidNpadButton_Minus, GPAD_BUTTON_BACK },
};

// JNI entry points of libGame.so (see PORT_NOTES_2.1.131.md for signatures)
static void (* implOnActivityCreated)(void *env, void *cls, void *services, int isFirstRun);
static void (* implOnInitialSetup)(void *env, void *cls, void *deviceInfo, void *assetMgr, void *paths, void *args);
static void (* implOnSurfaceCreated)(void *env, void *cls);
static void (* implOnSurfaceChanged)(void *env, void *cls, void *surface, int w, int h);
static void (* implOnResume)(void *env, void *cls);
static void (* implOnPause)(void *env, void *cls);
static void (* implOnDrawFrame)(void *env, void *cls, float dt);
static void (* implOnGamepadConnected)(void *env, void *cls, int id);
static void (* implOnGamepadButtonDown)(void *env, void *cls, int id, int keycode);
static void (* implOnGamepadButtonUp)(void *env, void *cls, int id, int keycode);
static void (* implOnGamepadAxesChanged)(void *env, void *cls, int id, float lx, float ly, float rx, float ry, float lt, float rt);
static void (* implOnTouchStart)(void *env, void *cls, int id, float x, float y);
static void (* implOnTouchMove)(void *env, void *cls, int id, float x, float y);
static void (* implOnTouchEnd)(void *env, void *cls, int id, float x, float y);
static void (* implOnNetworkChanged)(void *env, void *cls, int type);
static void (* implOnHttpRequestError)(void *env, void *cls, int id, int error);
static void (* implOnRockstarCloudDisabledComplete)(void *env, void *cls);
static void (* implOnRockstarDeleteAccountComplete)(void *env, void *cls);
static void (* implOnRockstarGateComplete)(void *env, void *cls, int gate, int accepted);
static void (* implOnRockstarIdChanged)(void *env, void *cls, void *id);
static void (* implOnRockstarInitialComplete)(void *env, void *cls);
static void (* implOnRockstarSetup)(void *env, void *cls, void *environment, void *title_id);
static void (* implOnRockstarSignInComplete)(void *env, void *cls);
static void (* implOnRockstarSignOutComplete)(void *env, void *cls);
static void (* implOnRockstarStateChanged)(void *env, void *cls, int signed_in);
static void (* implOnRockstarTicketChanged)(void *env, void *cls, void *ticket);
static int  (* implIsInitialized)(void *env, void *cls);

static void resolve_entry_points(void) {
  #define ENTRY(var, sym) var = (void *)so_find_addr_rx(&game_mod, "Java_com_rockstargames_oswrapper_GameNative_" sym)
  ENTRY(implOnActivityCreated, "implOnActivityCreated");
  ENTRY(implOnInitialSetup, "implOnInitialSetup");
  ENTRY(implOnSurfaceCreated, "implOnSurfaceCreated");
  ENTRY(implOnSurfaceChanged, "implOnSurfaceChanged");
  ENTRY(implOnResume, "implOnResume");
  ENTRY(implOnPause, "implOnPause");
  ENTRY(implOnDrawFrame, "implOnDrawFrame");
  ENTRY(implOnGamepadConnected, "implOnGamepadConnected");
  ENTRY(implOnGamepadButtonDown, "implOnGamepadButtonDown");
  ENTRY(implOnGamepadButtonUp, "implOnGamepadButtonUp");
  ENTRY(implOnGamepadAxesChanged, "implOnGamepadAxesChanged");
  ENTRY(implOnTouchStart, "implOnTouchStart");
  ENTRY(implOnTouchMove, "implOnTouchMove");
  ENTRY(implOnTouchEnd, "implOnTouchEnd");
  ENTRY(implOnNetworkChanged, "implOnNetworkChanged");
  ENTRY(implOnHttpRequestError, "implOnHttpRequestError");
  ENTRY(implOnRockstarCloudDisabledComplete, "implOnRockstarCloudDisabledComplete");
  ENTRY(implOnRockstarDeleteAccountComplete, "implOnRockstarDeleteAccountComplete");
  ENTRY(implOnRockstarGateComplete, "implOnRockstarGateComplete");
  ENTRY(implOnRockstarIdChanged, "implOnRockstarIdChanged");
  ENTRY(implOnRockstarInitialComplete, "implOnRockstarInitialComplete");
  ENTRY(implOnRockstarSetup, "implOnRockstarSetup");
  ENTRY(implOnRockstarSignInComplete, "implOnRockstarSignInComplete");
  ENTRY(implOnRockstarSignOutComplete, "implOnRockstarSignOutComplete");
  ENTRY(implOnRockstarStateChanged, "implOnRockstarStateChanged");
  ENTRY(implOnRockstarTicketChanged, "implOnRockstarTicketChanged");
  ENTRY(implIsInitialized, "implIsInitialized");
  #undef ENTRY
}

// ---------------------------------------------------------------------------
// loading-screen CPU boost: a chapter/savegame load runs entirely inside one
// long implOnDrawFrame call, but the game keeps presenting its loading
// screen from within it -- so the eglSwapBuffers hook is the one place that
// can see a load while it is still running. a swap arriving while the
// current draw call has already been going for >80ms only happens on
// loading screens (gameplay frames swap after 16-50ms).
// ---------------------------------------------------------------------------

static volatile u64 draw_start_tick = 0; // nonzero while inside implOnDrawFrame
static int load_boosted = 0;
static u64 load_boost_until = 0;

// called from the eglSwapBuffers hook in movie_player.c
void loading_swap_tick(void) {
  const u64 start = draw_start_tick;
  if (!start)
    return;
  const u64 now = armGetSystemTick();
  const u64 freq = armGetSystemTickFreq();
  if (now - start > freq / 12) { // current draw running for >~80ms
    if (!load_boosted) {
      load_boosted = 1;
      cpu_boost(1);
    }
    // keep boosting while loading frames keep coming; the main loop drops
    // the boost once the game has been back to normal for a second
    load_boost_until = now + freq;
  }
}

// ---------------------------------------------------------------------------
// touchscreen (handheld mode): finger states from the panel are translated
// into the start/move/end events android's view layer used to deliver.
// libnx reports coordinates in the panel's native 1280x720 space.
//
// the engine's UIDraw() skips the on-screen button HUD when the exported
// "hasJoystick" global is set, so we flip it with whatever input was used
// last: controller hides the touch HUD, touching the screen brings it back.
// ---------------------------------------------------------------------------

static uint8_t *ui_has_joystick = NULL; // resolved from libGame.so

static void set_input_mode(int controller) {
  if (ui_has_joystick && *ui_has_joystick != (uint8_t)controller) {
    *ui_has_joystick = (uint8_t)controller;
    debugPrintf("input mode: %s\n", controller ? "controller" : "touch");
  }
}

#define MAX_TOUCHES 10

typedef struct {
  int active;
  float x, y;
} TouchSlot;

static TouchSlot touch_prev[MAX_TOUCHES];

static void update_touch(void) {
  if (!config.touchscreen)
    return;

  HidTouchScreenState state = { 0 };
  if (!hidGetTouchScreenStates(&state, 1))
    return;

  const float sx = (float)screen_width / 1280.0f;
  const float sy = (float)screen_height / 720.0f;

  int seen[MAX_TOUCHES] = { 0 };
  for (int i = 0; i < state.count; i++) {
    const HidTouchState *t = &state.touches[i];
    const int id = (int)(t->finger_id % MAX_TOUCHES);
    const float x = (float)t->x * sx;
    const float y = (float)t->y * sy;
    seen[id] = 1;
    if (!touch_prev[id].active) {
      debugPrintf("touch start %d (%.0f, %.0f)\n", id, x, y);
      set_input_mode(0);
      implOnTouchStart(fake_env, NULL, id, x, y);
    } else if (x != touch_prev[id].x || y != touch_prev[id].y) {
      implOnTouchMove(fake_env, NULL, id, x, y);
    }
    touch_prev[id].active = 1;
    touch_prev[id].x = x;
    touch_prev[id].y = y;
  }

  for (int id = 0; id < MAX_TOUCHES; id++) {
    if (touch_prev[id].active && !seen[id]) {
      debugPrintf("touch end %d\n", id);
      implOnTouchEnd(fake_env, NULL, id, touch_prev[id].x, touch_prev[id].y);
      touch_prev[id].active = 0;
    }
  }
}

static PadState pad;
static u64 pad_prev = 0;

static void update_gamepad(void) {
  padUpdate(&pad);
  const u64 down = padGetButtons(&pad);
  const u64 changed = down ^ pad_prev;

  for (unsigned int i = 0; i < sizeof(pad_map) / sizeof(*pad_map); i++) {
    if (changed & pad_map[i].hid) {
      if (down & pad_map[i].hid) {
        debugPrintf("gamepad button down %d\n", pad_map[i].button);
        set_input_mode(1);
        implOnGamepadButtonDown(fake_env, NULL, 0, pad_map[i].button);
        // the game ignores input while waiting for a movie
        movie_skip();
      } else {
        debugPrintf("gamepad button up %d\n", pad_map[i].button);
        implOnGamepadButtonUp(fake_env, NULL, 0, pad_map[i].button);
      }
    }
  }
  pad_prev = down;

  const float scale = 1.f / 32767.0f;
  const HidAnalogStickState ls = padGetStickPos(&pad, 0);
  const HidAnalogStickState rs = padGetStickPos(&pad, 1);
  float lx = (float)ls.x * scale;
  float ly = (float)ls.y * -scale;
  if (down & HidNpadButton_Left)  lx = -1.0f;
  if (down & HidNpadButton_Right) lx =  1.0f;
  if (down & HidNpadButton_Up)    ly = -1.0f;
  if (down & HidNpadButton_Down)  ly =  1.0f;

  // Android Y axes point down.
  const float axes[6] = {
    lx, ly,
    (float)rs.x * scale, (float)rs.y * -scale,
    (down & HidNpadButton_ZL) ? 1.0f : 0.0f,
    (down & HidNpadButton_ZR) ? 1.0f : 0.0f,
  };

  // only dispatch into the engine when something actually moved
  static float prev_axes[6];
  if (memcmp(axes, prev_axes, sizeof(axes)) != 0) {
    memcpy(prev_axes, axes, sizeof(axes));
    implOnGamepadAxesChanged(fake_env, NULL, 0,
        axes[0], axes[1], axes[2], axes[3], axes[4], axes[5]);
  }
}

static void dispatch_rockstar_events(void) {
  JniRockstarEvent event;
  int dispatched = 0;
  while (dispatched < 32 && jni_pop_pending_rockstar(&event)) {
    dispatched++;
    debugPrintf("JNI: dispatch rockstar event %d\n", event.type);
    switch (event.type) {
      case JNI_RS_INITIAL_COMPLETE:
        implOnRockstarInitialComplete(fake_env, NULL);
        break;
      case JNI_RS_SIGN_IN_COMPLETE:
        implOnRockstarSignInComplete(fake_env, NULL);
        break;
      case JNI_RS_SIGN_OUT_COMPLETE:
        implOnRockstarSignOutComplete(fake_env, NULL);
        break;
      case JNI_RS_CLOUD_DISABLED_COMPLETE:
        implOnRockstarCloudDisabledComplete(fake_env, NULL);
        break;
      case JNI_RS_DELETE_ACCOUNT_COMPLETE:
        implOnRockstarDeleteAccountComplete(fake_env, NULL);
        break;
      case JNI_RS_GATE_COMPLETE:
        implOnRockstarGateComplete(fake_env, NULL, event.gate, event.accepted);
        break;
      case JNI_RS_STATE_CHANGED:
        implOnRockstarStateChanged(fake_env, NULL, event.signed_in);
        break;
      case JNI_RS_ID_CHANGED:
        implOnRockstarIdChanged(fake_env, NULL, event.value ? event.value : jni_make_string(""));
        break;
      case JNI_RS_TICKET_CHANGED:
        implOnRockstarTicketChanged(fake_env, NULL, event.value ? event.value : jni_make_string(""));
        break;
      case JNI_RS_SETUP:
        implOnRockstarSetup(fake_env, NULL, event.environment, event.title_id);
        break;
      default:
        debugPrintf("JNI: unknown rockstar event %d\n", event.type);
        break;
    }
  }
  if (dispatched == 32)
    debugPrintf("JNI: rockstar dispatch batch limit reached\n");
}

int main(void) {
  saltynx_start();
  atexit(saltynx_stop);
  // run the CPU at full clock for the entire boot; dropped back to normal
  // once the menu has rendered a few frames (see the main loop)
  cpu_boost(1);

  // try to read the config file and create one with default values if it's missing
  if (read_config(CONFIG_NAME) < 0)
    write_config(CONFIG_NAME);

  check_syscalls();
  check_data();

  // calculate actual screen size
  set_screen_size(config.screen_width, config.screen_height);

  debugPrintf("heap size = %u KB\n", (unsigned)(heap_newlib_size / 1024));
  debugPrintf(" lib base = %p\n", heap_so_base);
  debugPrintf("  lib max = %u KB\n", heap_so_limit / 1024);

  // load the C++ runtime first, then the game; the game's std::/__cxa_
  // imports resolve into libc++_shared
  if (so_load(&cxx_mod, CXX_SO_NAME, heap_so_base, heap_so_limit) < 0)
    fatal_error("Could not load\n%s.", CXX_SO_NAME);

  void *game_base = (void *)ALIGN_MEM((uintptr_t)heap_so_base + cxx_mod.load_size, 0x1000);
  const size_t game_limit = heap_so_limit - ((uintptr_t)game_base - (uintptr_t)heap_so_base);
  if (so_load(&game_mod, SO_NAME, game_base, game_limit) < 0)
    fatal_error("Could not load\n%s.", SO_NAME);

  // won't save without it
  mkdir("savegames", 0777);
  move_root_saves();

  update_imports();

  so_relocate(&cxx_mod);
  so_relocate(&game_mod);
  so_resolve(&cxx_mod, dynlib_functions, dynlib_numfunctions, 1);
  so_resolve(&game_mod, dynlib_functions, dynlib_numfunctions, 1);

  patch_game();

  // can't set it in the initializer because it's not constant
  stderr_fake = stderr;

  // resolve before finalize: lookups after free_temp still work, but
  // grabbing everything now keeps the failure point early and obvious
  resolve_entry_points();
  int (* JNI_OnLoad)(void *vm, void *reserved) = (void *)so_find_addr_rx(&game_mod, "JNI_OnLoad");
  void (* NVThreadInit)(void *vm) = (void *)so_find_addr_rx(&game_mod, "_Z12NVThreadInitP7_JavaVM");
  void (* ShowJoystick)(int show) = (void *)so_find_addr_rx(&game_mod, "_Z12ShowJoystickb");
  ui_has_joystick = (uint8_t *)so_find_addr_rx(&game_mod, "hasJoystick");

  so_finalize(&cxx_mod);
  so_finalize(&game_mod);
  so_flush_caches(&cxx_mod);
  so_flush_caches(&game_mod);

  // C++ runtime initializers must run before the game's
  so_execute_init_array(&cxx_mod);
  so_execute_init_array(&game_mod);

  so_free_temp(&cxx_mod);
  so_free_temp(&game_mod);

  jni_init();
  NVThreadInit(fake_vm);

  debugPrintf("calling JNI_OnLoad\n");
  JNI_OnLoad(fake_vm, NULL);

  // fake Java objects handed to the game
  void *services = jni_make_object("GamePlatformServices");
  void *device_info = jni_make_object("DeviceInfo");
  void *asset_mgr = jni_make_object("AssetManager");
  void *surface = jni_make_object("Surface");
  // TODO: contents/order of these two unknown; Android passes two strings
  // in each array and implOnInitialSetup reads both unconditionally.
  const char *path_strs[] = { ".", "." };
  void *paths = jni_make_string_array(2, path_strs);
  const char *arg_strs[] = { "", "" };
  void *args = jni_make_string_array(2, arg_strs);

  debugPrintf("implOnActivityCreated\n");
  implOnActivityCreated(fake_env, NULL, services, 0);

  debugPrintf("implOnInitialSetup\n");
  implOnInitialSetup(fake_env, NULL, device_info, asset_mgr, paths, args);

  debugPrintf("implOnSurfaceCreated\n");
  implOnSurfaceCreated(fake_env, NULL);

  debugPrintf("implOnSurfaceChanged %dx%d\n", screen_width, screen_height);
  implOnSurfaceChanged(fake_env, NULL, surface, screen_width, screen_height);

  // tell the game we're offline so the Rockstar services don't wait around
  implOnNetworkChanged(fake_env, NULL, 0);

  padConfigureInput(8, HidNpadStyleSet_NpadStandard);
  padInitializeAny(&pad);
  hidInitializeTouchScreen();
  implOnGamepadConnected(fake_env, NULL, 0);

  debugPrintf("implOnResume\n");
  implOnResume(fake_env, NULL);

  ShowJoystick(0);
  // start in controller mode: the touch button HUD stays hidden until the
  // screen is actually touched
  set_input_mode(1);

  debugPrintf("implIsInitialized = %d\n", implIsInitialized(fake_env, NULL));

  // main loop, replicating what GameThread/GameView did on android
  const u64 tick_freq = armGetSystemTickFreq();
  u64 last_tick = armGetSystemTick();
  int boot_frames = 0;

  while (appletMainLoop() && !jni_quit_requested) {
    // fail whatever http requests the game queued up
    int http_id;
    while ((http_id = jni_pop_pending_http()) >= 0)
      implOnHttpRequestError(fake_env, NULL, http_id, -1);

    dispatch_rockstar_events();

    update_gamepad();
    update_touch();

    const u64 now = armGetSystemTick();
    float dt = (float)(now - last_tick) / (float)tick_freq;
    last_tick = now;
    if (dt <= 0.0f || dt > 0.5f)
      dt = 1.0f / 60.0f;

    draw_start_tick = armGetSystemTick();
    implOnDrawFrame(fake_env, NULL, dt);
    draw_start_tick = 0;

    // keeps movie playback going when the game stops rendering during it
    movie_main_loop_tick();

    if (boot_frames < 10) {
      // the heavy boot loading happens inside the first few draw frames;
      // once the menu is up, return to normal clocks
      if (++boot_frames == 10)
        cpu_boost(0);
    } else if (load_boosted && armGetSystemTick() > load_boost_until) {
      // the loading screen ended (see loading_swap_tick)
      load_boosted = 0;
      cpu_boost(0);
    }
  }

  debugPrintf("shutting down\n");
  implOnPause(fake_env, NULL);

  movie_stop();
  deinit_openal();

  extern void NX_NORETURN __libnx_exit(int rc);
  __libnx_exit(0);

  return 0;
}
