#include "settings.h"
#include "project.h"

#include <SDL3/SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "input_bind.h"

// LARECOMP_SETTINGS=<path>: another settings file (test runs never touch the player's)
static const char *settings_file(void) {
    const char *e = getenv("LARECOMP_SETTINGS");
    return e && *e ? e : "user/nova.ini";  // (runtime/paths.c: the player's files in user/)
}

Settings g_settings = {
    .res_lines = 2160,
    .frame_rate = 60,
    .hdr_peak = 1000,
    .hdr_white = 200,
    .hdr_boost = 0.4f,
    .gamma = 1.0f,
    .volume = 1.0f,
    .reverb = true,
    .audio_quality = AUDIO_QUALITY_CLASSIC,
    .low_latency_audio = true,
    .deadzone = {0.05f, 0.05f},
    .rumble = true,
    .rumble_strength = 1.0f,
    .hd_rumble = true,
    .gyro = true,
    .stick_pointer = true,
    .stick_pointer_speed = 100,
    .yoshi_aim = YOSHI_AIM_LIGHT,
    .wiimote = true,
    .wiimote_area = 0.5f,
    .wiimote_smooth = 0.3f,
    .fast_forward = 3,
    .check_updates = true,
    .ach_popups = true,
};

// The languages both games have text for (romfs: UsEnglish, EuEnglish, UsSpanish ...), as the Switch codes them
const char *const g_language_codes[N_LANGUAGES] = {"auto", "ja", "en-US", "en-GB", "es-419", "es", "fr-CA", "fr", "pt-BR",
                                                   "de", "it", "nl", "ko", "zh-Hans", "zh-Hant"};
const char *const g_language_names[N_LANGUAGES] = {"Automatic", "Japanese", "English (US)", "English (UK)",
                                                   "Spanish (Latin America)", "Spanish (Spain)", "French (Canada)",
                                                   "French (France)", "Portuguese (Brazil)", "German", "Italian", "Dutch",
                                                   "Korean", "Chinese (Simplified)", "Chinese (Traditional)"};

// Automatic: the first of the computer's languages that the games have, else English
static const char *host_language(void) {
    static const char *is;
    if (is) return is;
    int n = 0;
    SDL_Locale **l = SDL_GetPreferredLocales(&n);
    for (int i = 0; l && i < n && !is; i++) {
        const char *lang = l[i]->language, *at = l[i]->country ? l[i]->country : "";
        if (!strcmp(lang, "en")) is = !strcmp(at, "US") || !*at || !strcmp(at, "CA") ? "en-US" : "en-GB";
        else if (!strcmp(lang, "es")) is = !*at || !strcmp(at, "ES") ? "es" : "es-419";
        else if (!strcmp(lang, "fr")) is = !strcmp(at, "CA") ? "fr-CA" : "fr";
        else if (!strcmp(lang, "pt")) is = "pt-BR";
        else if (!strcmp(lang, "zh")) is = !strcmp(at, "TW") || !strcmp(at, "HK") || !strcmp(at, "MO") ? "zh-Hant" : "zh-Hans";
        else for (int k = 1; k < N_LANGUAGES && !is; k++) if (!strcmp(lang, g_language_codes[k])) is = g_language_codes[k];
    }
    SDL_free(l);
    return is = is ? is : "en-US";
}
const char *settings_language(void) {
    int i = g_settings.language;
    return i > LANG_AUTO && i < N_LANGUAGES ? g_language_codes[i] : host_language();
}

// Steam sets SteamDeck=1 for what it starts on a Deck (Game Mode and Desktop Mode); started otherwise, the board says
// it (/sys/class/dmi/id: Valve's Jupiter - the LCD model - or Galileo - the OLED).
bool settings_on_steam_deck(void) {
#ifdef __linux__
    static int deck = -1;
    if (deck < 0) {
        const char *e = getenv("SteamDeck");
        deck = e && atoi(e) == 1;
        char vendor[64] = "", product[64] = "";
        FILE *f = fopen("/sys/class/dmi/id/board_vendor", "r");
        if (f) { if (!fgets(vendor, sizeof vendor, f)) vendor[0] = 0; fclose(f); }
        f = fopen("/sys/class/dmi/id/product_name", "r");
        if (f) { if (!fgets(product, sizeof product, f)) product[0] = 0; fclose(f); }
        if (!strncmp(vendor, "Valve", 5) && (!strncmp(product, "Jupiter", 7) || !strncmp(product, "Galileo", 7))) deck = 1;
    }
    return deck;
#else
    return false;
#endif
}

static void log_settings(bool all);

// One value in its range (not a number, or outside: the nearest end)
static float within(float v, float lo, float hi) { return v >= lo ? v <= hi ? v : hi : lo; }
static int one_of(const char *val, const char *const *names, int n) {
    for (int i = 0; i < n; i++) if (!strcmp(val, names[i])) return i;
    return 0;
}
static const char *const k_audio_quality[AUDIO_QUALITY_COUNT] = {"stock", "jdsp48_hq", "wii_hq", "wii_clarity"};
static const char *const k_vsync[] = {"mailbox", "fifo", "fifo_relaxed", "immediate"}, *const k_tilt[] = {"no_gyro", "always", "never"},
                  *const k_speakers[SPEAKERS_COUNT] = {"auto", "stereo", "5.1", "7.1"}, *const k_face[FACE_COUNT] = {"labels", "nintendo"},
                  *const k_icons[] = {"auto", "switch", "xbox", "playstation", "keys"}, *const k_yoshi_aim[] = {"off", "light", "strong"};

void settings_load(void) {
    static bool loaded;
    if (loaded) return;
    loaded = true;
    Settings *s = &g_settings;
    FILE *f = fopen(settings_file(), "r");
    if (!f) { log_settings(true); return; }  // (a first start)
    char line[2200];
    for (bool first = true; fgets(line, sizeof line, f); first = false) {
        char key[64], val[2100] = "";
        const char *p = first && !memcmp(line, "\xEF\xBB\xBF", 3) ? line + 3 : line;  // (an editor's UTF-8 mark)
        if (sscanf(p, " %63[^= ] = %2099[^\n]", key, val) < 1) continue;
        for (size_t n = strlen(val); n && (val[n - 1] == '\r' || val[n - 1] == ' '); n--) val[n - 1] = 0;
        const int n = atoi(val);
        const float v = (float)atof(val);
#define KEY(k) else if (!strcmp(key, k))
        if (key[0] == '#') continue;
        KEY("aspect") s->aspect = !strcmp(val, "original") ? ASPECT_ORIGINAL : !strcmp(val, "16:10") ? ASPECT_16_10 : ASPECT_UNLOCKED;
        KEY("fullscreen") s->fullscreen = n != 0;
        KEY("resolution") {  // match, 75%, 50%, <lines>p
            s->res_mode = !strcmp(val, "75%") ? RES_Q75 : !strcmp(val, "50%") ? RES_Q50 : n >= 360 && n <= 8640 ? RES_FIXED : RES_MATCH;
            if (s->res_mode == RES_FIXED) s->res_lines = n;
        }
        KEY("frame_rate") s->frame_rate = n >= 60 && n <= 480 ? n : 60;
        KEY("vsync") s->vsync_mode = one_of(val, k_vsync, 4);
        KEY("show_fps") s->show_fps = n != 0;
        KEY("hdr") s->hdr = n != 0;
        KEY("hdr_peak") s->hdr_peak = within(v, 400, 4000);
        KEY("hdr_white") s->hdr_white = within(v, 80, 400);
        KEY("hdr_boost") s->hdr_boost = within(v, 0, 1);
        KEY("gamma") s->gamma = within(v, 0.5f, 1.5f);
        KEY("volume") s->volume = within(v, 0, 1);
        KEY("reverb") s->reverb = n != 0;
        KEY("speakers") s->speakers = one_of(val, k_speakers, SPEAKERS_COUNT);
        KEY("audio_quality") {
            s->audio_quality = AUDIO_QUALITY_CLASSIC;
            for (int i = 0; i < AUDIO_QUALITY_COUNT; ++i)
                if (!strcmp(val, k_audio_quality[i])) s->audio_quality = i;
        }
        KEY("low_latency_audio") s->low_latency_audio = !strcmp(val, "1");
        KEY("deadzone_left") s->deadzone[0] = within(v, 0, DEADZONE_MAX);
        KEY("deadzone_right") s->deadzone[1] = within(v, 0, DEADZONE_MAX);
        KEY("face_buttons") s->face_buttons = one_of(val, k_face, FACE_COUNT);
        KEY("button_icons") s->button_icons = one_of(val, k_icons, 5);
        KEY("rumble") s->rumble = n != 0;
        KEY("rumble_strength") s->rumble_strength = within(v, 0, RUMBLE_STRENGTH_MAX);
        KEY("hd_rumble") s->hd_rumble = n != 0;
        KEY("gyro") s->gyro = n != 0;
        KEY("stick_pointer") s->stick_pointer = n != 0;
        KEY("stick_pointer_speed") s->stick_pointer_speed = within(v, 25, 400);
        KEY("stick_tilt") s->stick_tilt = one_of(val, k_tilt, 3);
        KEY("yoshi_aim") s->yoshi_aim = one_of(val, k_yoshi_aim, 3);
        KEY("yoshi_auto_aim") s->yoshi_auto = n != 0;
        KEY("steam_controller_direct") s->steam_controller_direct = n != 0;
        KEY("wiimote") s->wiimote = n != 0;
        KEY("wiimote_mid") sscanf(val, "%f %f", &s->wiimote_mid[0], &s->wiimote_mid[1]);
        KEY("wiimote_area") s->wiimote_area = within(v, 0.2f, 1);
        KEY("wiimote_smooth") s->wiimote_smooth = within(v, 0, 0.9f);
        KEY("cheat_health") s->cheat_health = n != 0;
        KEY("cheat_lives") s->cheat_lives = n != 0;
        KEY("cheat_star_bits") s->cheat_star_bits = n != 0;
        KEY("fast_forward") s->fast_forward = n >= 2 && n <= 4 ? n : 3;
        KEY("language") s->language = one_of(val, g_language_codes, N_LANGUAGES);
        KEY("last_game") s->last_game = n == 1;
        KEY("check_updates") s->check_updates = n != 0;
        KEY("achievements") s->achievements = n != 0;
        KEY("achievement_popups") s->ach_popups = n != 0;
        KEY("texpack_prefetch") s->texpack_prefetch = n != 0;
        KEY("mods_order") snprintf(s->mods_order, sizeof s->mods_order, "%s", val);
        KEY("mods_disabled") snprintf(s->mods_disabled, sizeof s->mods_disabled, "%s", val);
        else bind_settings_load(key, val);  // (bind_pad_*, bind_key_*: runtime/hle/bindings.c)
#undef KEY
    }
    fclose(f);
    LOG("[settings] loaded %s\n", settings_file());
    log_settings(true);
}

// The settings as nova.ini has them, written through put: to the file, or to a buffer (Out.s) for the log
typedef struct { FILE *f; char *s; size_t n, cap; } Out;
static void put(void *ctx, const char *fmt, ...) {
    Out *o = ctx;
    va_list ap;
    va_start(ap, fmt);
    if (o->f) vfprintf(o->f, fmt, ap);
    else if (o->n + 1 < o->cap) {
        int k = vsnprintf(o->s + o->n, o->cap - o->n, fmt, ap);
        if (k > 0) o->n = o->n + (size_t)k < o->cap ? o->n + (size_t)k : o->cap - 1;
    }
    va_end(ap);
}

static void write_settings(void *o) {
    const Settings *s = &g_settings;
    put(o, "# " PROJECT_NAME "'s settings (the menu edits them: F1, or Back + Start on a controller)\n");
    put(o, "aspect = %s\nfullscreen = %d\n", s->aspect == ASPECT_ORIGINAL ? "original" : s->aspect == ASPECT_16_10 ? "16:10" : "unlocked", s->fullscreen);
    if (s->res_mode == RES_FIXED) put(o, "resolution = %dp\n", s->res_lines);
    else put(o, "resolution = %s\n", s->res_mode == RES_Q75 ? "75%" : s->res_mode == RES_Q50 ? "50%" : "match");
    put(o, "frame_rate = %d\nvsync = %s\nshow_fps = %d\n", s->frame_rate, k_vsync[s->vsync_mode & 3], s->show_fps);
    put(o, "gamma = %.2f\nhdr = %d\nhdr_peak = %.0f\nhdr_white = %.0f\nhdr_boost = %.2f\n", s->gamma, s->hdr, s->hdr_peak, s->hdr_white, s->hdr_boost);
    put(o, "volume = %.2f\nreverb = %d\nspeakers = %s\n", s->volume, s->reverb, k_speakers[s->speakers & 3]);
    put(o, "audio_quality = %s\nlow_latency_audio = %d\n",
        k_audio_quality[(unsigned)s->audio_quality < AUDIO_QUALITY_COUNT ? s->audio_quality : AUDIO_QUALITY_CLASSIC],
        s->low_latency_audio);
    put(o, "deadzone_left = %.2f\ndeadzone_right = %.2f\nface_buttons = %s\n", s->deadzone[0], s->deadzone[1], k_face[s->face_buttons & 1]);
    put(o, "button_icons = %s\n", k_icons[(unsigned)s->button_icons < 5 ? s->button_icons : 0]);
    put(o, "rumble = %d\nrumble_strength = %.2f\nhd_rumble = %d\n", s->rumble, s->rumble_strength, s->hd_rumble);
    put(o, "gyro = %d\nstick_pointer = %d\nstick_pointer_speed = %g\nstick_tilt = %s\n", s->gyro, s->stick_pointer, s->stick_pointer_speed,
        k_tilt[s->stick_tilt % 3]);
    put(o, "yoshi_aim = %s\nyoshi_auto_aim = %d\n", k_yoshi_aim[(unsigned)s->yoshi_aim % 3], s->yoshi_auto);
    if (s->steam_controller_direct) put(o, "steam_controller_direct = 1\n");
    put(o, "wiimote = %d\nwiimote_mid = %.4f %.4f\nwiimote_area = %.2f\nwiimote_smooth = %.2f\n", s->wiimote, s->wiimote_mid[0], s->wiimote_mid[1],
        s->wiimote_area, s->wiimote_smooth);
    put(o, "cheat_health = %d\ncheat_lives = %d\ncheat_star_bits = %d\n", s->cheat_health, s->cheat_lives, s->cheat_star_bits);
    put(o, "fast_forward = %d\nlanguage = %s\nlast_game = %d\ncheck_updates = %d\n", s->fast_forward, g_language_codes[(unsigned)s->language < N_LANGUAGES ? s->language : 0], s->last_game,
        s->check_updates);
    put(o, "achievements = %d\nachievement_popups = %d\ntexpack_prefetch = %d\n", s->achievements, s->ach_popups, s->texpack_prefetch);
    if (s->mods_order[0]) put(o, "mods_order = %s\n", s->mods_order);
    if (s->mods_disabled[0]) put(o, "mods_disabled = %s\n", s->mods_disabled);
    bind_settings_save(put, o);
}

// The settings in the log (bug reports: what the player had set): all of them once, as "key value" pairs, then each
// change as it's saved ("[settings] changed: frame_rate 60 -> 120"). Not the Wii Remote's calibrated middle.
static char g_logged[16384];  // the ini text last logged
static bool logged_key(const char *key, size_t klen) { return klen != 11 || strncmp(key, "wiimote_mid", klen); }
static void settings_text(char *buf, size_t cap) {
    Out o = {NULL, buf, 0, cap};
    buf[0] = 0;
    write_settings(&o);
}
// An ini text's next "key = value" line from *at (comments and others skipped): false at the end
static bool ini_next(const char **at, const char **key, size_t *klen, const char **val, size_t *vlen) {
    while (**at) {
        const char *l = *at, *e = strchr(l, '\n');
        size_t len = e ? (size_t)(e - l) : strlen(l);
        *at = l + len + (e ? 1 : 0);
        const char *eq = memchr(l, '=', len);
        if (l[0] == '#' || !eq || eq - l < 2 || eq[-1] != ' ') continue;
        *key = l, *klen = (size_t)(eq - l) - 1;
        *val = eq + 1 < l + len && eq[1] == ' ' ? eq + 2 : eq + 1, *vlen = (size_t)(l + len - *val);
        return true;
    }
    return false;
}
// key's value in an ini text, or NULL
static const char *ini_value(const char *text, const char *key, size_t klen, size_t *vlen) {
    const char *k, *v;
    size_t kl;
    for (const char *at = text; ini_next(&at, &k, &kl, &v, vlen);)
        if (kl == klen && !strncmp(k, key, klen)) return v;
    return NULL;
}
static void log_settings(bool all) {
    static char now[sizeof g_logged], out[8192];
    settings_text(now, sizeof now);
    size_t n = 0;
    // all: each setting; else what changed: the keys now (new or another value), then the ones gone (back to their
    // defaults, as a binding is when it's set back)
    for (int pass = 0; pass < (all ? 1 : 2); pass++) {
        const char *text = pass ? g_logged : now, *other = pass ? now : g_logged, *k, *v;
        size_t kl, vl;
        for (const char *at = text; ini_next(&at, &k, &kl, &v, &vl) && n + 80 < sizeof out;) {
            if (!logged_key(k, kl)) continue;
            size_t ol = 0;
            const char *ov = all ? NULL : ini_value(other, k, kl, &ol);
            int w = 0;
            const char *sep = n ? ", " : "";
            if (all) w = snprintf(out + n, sizeof out - n, "%s%.*s %.*s", sep, (int)kl, k, (int)vl, v);
            else if (pass == 0 && (!ov || ol != vl || memcmp(ov, v, vl)))
                w = snprintf(out + n, sizeof out - n, "%s%.*s %.*s -> %.*s", sep, (int)kl, k, ov ? (int)ol : 7,
                             ov ? ov : "default", (int)vl, v);
            else if (pass == 1 && !ov)
                w = snprintf(out + n, sizeof out - n, "%s%.*s %.*s -> default", sep, (int)kl, k, (int)vl, v);
            if (w > 0) n = n + (size_t)w < sizeof out ? n + (size_t)w : sizeof out - 1;
        }
    }
    if (n) LOG(all ? "[settings] %s\n" : "[settings] changed: %s\n", out);
    memcpy(g_logged, now, sizeof g_logged);
}

void settings_save(void) {
    FILE *f = fopen(settings_file(), "w");
    if (!f) { LOG("[settings] cannot write %s\n", settings_file()); return; }
    Out o = {f};
    write_settings(&o);
    fclose(f);
    if (g_logged[0]) log_settings(false);
}
