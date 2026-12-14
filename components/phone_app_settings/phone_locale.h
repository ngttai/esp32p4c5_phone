#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PHONE_LANG_VI = 0,
    PHONE_LANG_EN = 1,
} phone_lang_t;

/** Load language and timezone from NVS and apply the timezone. */
void phone_locale_init(void);
phone_lang_t phone_lang_get(void);
void phone_lang_set(phone_lang_t lang);
/** Text for the current language. */
const char *phone_tr(const char *vi, const char *en);
int phone_tz_count(void);
/** Timezone label in the current language. */
const char *phone_tz_label(int idx);
int phone_tz_get(void);
void phone_tz_set(int idx);
/** Apply a POSIX TZ string now (not saved). */
void phone_locale_apply_posix(const char *posix);
/** Apply a fixed UTC offset in seconds, east positive (automatic zone; not saved). */
void phone_tz_apply_offset(int offset_s);
/** Apply the zone chosen in the list again (automatic zone turned off). */
void phone_tz_apply_manual(void);

/** Navigation (NVS key "nav_mode", applied at boot): true = the three-key navigation bar (swipe up shows it, default),
 * false = gestures (swipe from the left / right edge: back; quick swipe up: home; swipe up and hold: recents). */
bool phone_nav_bar(void);
void phone_nav_set_bar(bool bar);

/** Persistent small integer setting in NVS. */
int phone_pref_get(const char *key, int def);
void phone_pref_set(const char *key, int value);

#ifdef __cplusplus
}
#endif
