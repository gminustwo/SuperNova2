// The player's settings (user/nova.ini), edited from the menu (runtime/ui/menu.mm)
#pragma once
#include <stdbool.h>

enum { ASPECT_UNLOCKED = 0, ASPECT_ORIGINAL = 1, ASPECT_16_10 = 2 };  // the window's shape, 16:9, 16:10
enum { RES_MATCH = 0, RES_FIXED, RES_Q75, RES_Q50 };  // the window's own, res_lines lines, a share of the window's
enum { VSYNC_MAILBOX = 0, VSYNC_FIFO, VSYNC_FIFO_RELAXED, VSYNC_IMMEDIATE };  // the present mode (runtime/vk/device.c)
// What A, B, X and Y are on a controller: the buttons labeled so (Cross is A, Circle B, Square X, Triangle Y), or the ones
// where a Switch controller has them (A on the right)
enum { FACE_LABELS = 0, FACE_NINTENDO = 1, FACE_COUNT };
enum { SPEAKERS_AUTO = 0, SPEAKERS_STEREO = 1, SPEAKERS_51 = 2, SPEAKERS_71 = 3, SPEAKERS_COUNT };
enum { AUDIO_QUALITY_STOCK = 0, AUDIO_QUALITY_CLASSIC = 1, AUDIO_QUALITY_ADAPTIVE, AUDIO_QUALITY_CLARITY, AUDIO_QUALITY_COUNT };
enum { TILT_NO_GYRO = 0, TILT_ALWAYS = 1, TILT_NEVER = 2 };
enum { YOSHI_AIM_OFF = 0, YOSHI_AIM_LIGHT = 1, YOSHI_AIM_STRONG = 2 };
enum { LANG_AUTO = 0, N_LANGUAGES = 15 };  // the computer's language, then the games' own
extern const char *const g_language_codes[N_LANGUAGES];  // what the game is told: "auto", "ja", "en-US" ...
extern const char *const g_language_names[N_LANGUAGES];  // for the menu
#define DEADZONE_MAX 0.30f
#define RUMBLE_STRENGTH_MAX 2.0f

typedef struct {
    // Picture
    int aspect;            // ASPECT_*: the window's (4:3 to 32:9), or 16:9 or 16:10 with bars
    bool fullscreen;
    int res_mode;          // RES_*
    int res_lines;         // RES_FIXED: how many
    int frame_rate;        // pictures a second (60 and up; above 60 the ones in between are made: runtime/vk/between.c)
    int vsync_mode;        // VSYNC_*
    bool show_fps;
    bool hdr;              // (runtime/vk/hdr.c) from the next start on
    float hdr_peak, hdr_white;  // nits: the display's brightest, what white is
    float hdr_boost;       // how far what's near white goes towards the peak, 0..1
    float gamma;           // the picture's middle tones: 1 as the game makes them, more is brighter (runtime/vk/guest.c)
    // Sound
    float volume;          // 1 = 100%
    bool reverb;
    int speakers;          // SPEAKERS_*: the output's channels
    int audio_quality;     // AUDIO_QUALITY_*; requested for the next game boot
    bool low_latency_audio; // requested for the next game boot
    // Controls
    float deadzone[2];     // the left and the right stick's, a share of full tilt
    int face_buttons;      // FACE_*
    int button_icons;      // the buttons the game shows: 0 by what's played with, 1 a Switch controller's, 2 Xbox, 3 PlayStation, 4 the keys
    bool rumble;
    float rumble_strength; // 1 = 100%
    bool hd_rumble;        // the game's own vibration where the controller can (runtime/hle/rumble.c)
    bool gyro;             // the controller's gyro and accelerometer reach the game (runtime/hle/motion.c)
    bool stick_pointer;    // R held: the left stick moves the Star Pointer (runtime/hle/pointer.c)
    float stick_pointer_speed;  // percent: 100 takes it across the picture in 3/4 s
    int stick_tilt;        // TILT_*: the left stick steers what's steered by tilting (runtime/hle/motion.c)
    int yoshi_aim;         // YOSHI_AIM_*: what Yoshi's tongue can grab counts as pointed at near the pointer (runtime/hle/yoshi_aim.c)
    bool steam_controller_direct;  // (settings file only) SDL's own Steam Controller driver
    bool wiimote;          // a Wii Remote (+ Nunchuk) is used when one is found (runtime/hle/wiimote.c)
    float wiimote_mid[2];  // where it reads the screen's middle (Home sets it)
    float wiimote_area;    // how much of its camera's view the screen is (0.2..1; smaller: less movement)
    float wiimote_smooth;  // its pointer's smoothing, 0..0.9
    // Game
    int fast_forward;      // how many times as fast (runtime/hle/skip.c), 2 to 4
    bool yoshi_auto;       // Galaxy 2: Yoshi's tongue goes for the nearest thing it can grab, no pointer while he's ridden
                           // (runtime/hle/yoshi_aim.c; outranks yoshi_aim)
    bool cheat_health, cheat_lives, cheat_star_bits;  // none of them goes down (runtime/hle/cheats.c)
    int language;          // LANG_AUTO or an index into g_language_codes
    int last_game;         // the one played last, 0 or 1: the start screen points at it
    bool check_updates;    // the start screen asks GitHub for a newer release
    bool achievements;     // achievements are earned in play (runtime/hle/achievements.c; the Achievements page). Off by
                           // default: nothing pops up over the game until it's turned on
    bool ach_popups;       // ... each with a popup (off: still earned, and sent to RetroAchievements when logged in)
    bool texpack_prefetch; // the Dolphin texture packs' pictures all loaded as the game starts (runtime/vk/texpack.c)
    char mods_order[2048];     // mods (runtime/mods.c): their folders' names, highest priority first, '|' between them
    char mods_disabled[2048];  // ... and those switched off
} Settings;
extern Settings g_settings;

#ifdef __cplusplus
extern "C" {
#endif
void settings_load(void);
void settings_save(void);
const char *settings_language(void);  // the code the game is told
bool settings_on_steam_deck(void);
#ifdef __cplusplus
}
#endif
