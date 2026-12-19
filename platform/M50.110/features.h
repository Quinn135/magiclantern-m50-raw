#define FEATURE_VRAM_RGBA

// ML shares Canon's GUI RGBA layer (no XCM, so no dedicated layer).
// Remember which pixels ML drew so erasing them actually clears them;
// otherwise animated / redrawn ML UI leaves ghost copies on screen.
#define CONFIG_VRAM_RGBA_ERASE_TRACKING

// Don't Click Me menu looks to be intended as a place
// for devs to put custom code in debug.c run_test(),
// and allowing triggering from a menu context.
#define FEATURE_DONT_CLICK_ME

#define FEATURE_SHOW_SHUTTER_COUNT

// working but incomplete, some allocators don't report
// anything yet as they're faked / not yet found
#define FEATURE_SHOW_FREE_MEMORY

#define CONFIG_TSKMON
#define FEATURE_SHOW_TASKS
#define FEATURE_SHOW_CPU_USAGE
#define FEATURE_SHOW_GUI_EVENTS

#define CONFIG_ADDITIONAL_VERSION
#define FEATURE_SCREENSHOT

// enable global draw
#define FEATURE_GLOBAL_DRAW
#define FEATURE_CROPMARKS

// exposure tools for RAW: histogram / spotmeter from the LV raw buffer (CONFIG_RAW_LIVEVIEW),
// zebras from the LV YUV buffer. Not yet tried on the camera: on M50 they default to OFF
// (histogram.c, zebra.c), enable them in the Overlay menu.
#define FEATURE_HISTOGRAM
#define FEATURE_RAW_HISTOGRAM
#define FEATURE_SPOTMETER
#define FEATURE_RAW_SPOTMETER
#define FEATURE_ZEBRA
#define FEATURE_RAW_ZEBRAS       // zebras from the LV raw buffer: true sensor clipping ("RAW RGB")
#define FEATURE_FOCUS_PEAK       // default OFF already
#define FEATURE_WAVEFORM         // default OFF on 3:2 screens

// LiveView RAW via Canon's LV raw struct (LV_RAW_STRUCT_ADDR in consts.h), see DEV_PLAN.md
#define CONFIG_RAW_LIVEVIEW

// picture style getters (mlv_lite metadata). Picstyle props are not in
// property_whitelist.h, so the menu cannot write them yet.
#define FEATURE_PICSTYLE

// Enable remapping ROM pages to RAM
#define CONFIG_SGI_HANDLERS
#define CONFIG_MMU_REMAP

//~kitor: add bootdisk menu for easier testing on foreign camera :)
#define FEATURE_BOOTFLAG_MENU

// We can't yet rely on image capture.  Cam crashes due to null pointer,
// I think?  If it fails to AF lock, for example.
#define CONFIG_IMAGE_CAPTURE_NOT_WORKING

#define CONFIG_CRASH_LOG
#define CONFIG_AUTOBACKUP_ROM

#undef CONFIG_PROP_REQUEST_CHANGE
