/*
 * Level app: a two-axis spirit level, in two looks the user picks at the top (saved in NVS):
 *
 *  - Modern: two white rings, one fixed, one that slides toward the lower side; the tilt in large
 *    digits between them; the whole screen turns green when the board lies flat.
 *  - Classic: a round vial with tick marks and two straight vials (X under it, Y beside it); the
 *    bubbles float toward the higher side, like the bubble of a real level.
 *
 * Standing the board on one of its edges switches to edge mode: the angle of that edge against the
 * horizontal (a turning horizon line, or one long vial). The switch has hysteresis.
 *
 * Only the accelerometer of the IMU is used. "Calibrate" stores the current reading as the zero of
 * both axes (NVS), to cancel the mounting offset of the sensor and of the case.
 */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "esp_log.h"
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "esp_brookesia.hpp"
#ifdef ESP_UTILS_LOG_TAG
#   undef ESP_UTILS_LOG_TAG
#endif
#define ESP_UTILS_LOG_TAG "ph.level"
#include "esp_lib_utils.h"
#include "phone_fonts.h"
#include "phone_locale.h"
#include "phone_lock.h"
#include "phone_app_level.hpp"

#define APP_NAME "Thước thủy"

extern "C" const lv_image_dsc_t phone_level_icon;
LV_FONT_DECLARE(phone_font_level_96);
LV_FONT_DECLARE(phone_font_level_64);

using namespace esp_brookesia::systems;

namespace {

#define T(vi, en) phone_tr(vi, en)

/* Modern look */
constexpr uint32_t A_BG = 0x000000;
constexpr uint32_t A_LEVEL_BG = 0x1F9E4A;
constexpr uint32_t A_FG = 0xFFFFFF;
constexpr uint32_t A_SUB = 0x8E8E93;
constexpr int A_RING_D = 260;
constexpr int A_TRAVEL = 100;               // ring center travel, px

/* Classic look */
constexpr uint32_t B_BG = 0x15191D;
constexpr uint32_t B_FRAME = 0x3A3326;
constexpr uint32_t B_BRASS = 0x9A8550;
constexpr uint32_t B_LIQUID = 0x2C5E36;
constexpr uint32_t B_MARK = 0xE8F5D0;
constexpr uint32_t B_MARK_LEVEL = 0xFFE680;
constexpr uint32_t B_BUBBLE = 0xDFF3C6;
constexpr uint32_t B_TEXT = 0xF0E6C8;
constexpr uint32_t B_SUB = 0xA8A08A;
constexpr uint32_t B_BUTTON = 0x2A2F35;
constexpr int B_DIAL_D = 340;               // outer frame of the round vial
constexpr int B_LIQUID_D = B_DIAL_D - 40;
constexpr int B_BUBBLE_D = 56;
constexpr int B_DIAL_TRAVEL = B_LIQUID_D / 2 - B_BUBBLE_D / 2 - 6;
constexpr int B_VTUBE_H = B_DIAL_D;
constexpr int B_HTUBE_W = 440;
constexpr int B_TUBE_T = 56;                // tube thickness, frame included
constexpr int B_EDGE_TUBE_T = 84;

constexpr uint32_t COLOR_ERROR = 0xF87171;

constexpr float FULL_SCALE_DEG = 20.0f;     // tilt that puts a bubble at the end of its travel
constexpr float LEVEL_TOL_DEG = 0.5f;       // both axes below this: level
constexpr float CAL_MAX_DEG = 10.0f;        // refuse to calibrate when clearly not lying flat
constexpr float EDGE_ON_DEG = 55.0f;        // tilt from flat that enters edge mode
constexpr float EDGE_OFF_DEG = 40.0f;       // and leaves it
constexpr uint32_t PERIOD_MS = 40;
constexpr float SMOOTHING = 0.15f;          // low-pass of the accelerometer, per sample
constexpr float WAKE_DEG = 0.4f;            // tilt change that counts as "the user is using it"
constexpr uint32_t MSG_MS = 2500;           // how long an error replaces the axis line
constexpr float LSB_PER_G = 1000.0f / 0.061f;   // +-2 g range: 0.061 mg/LSB

/*
 * Sensor axes as seen on the screen (portrait, USB connector at the bottom).
 * An accelerometer at rest reads +1 g on the axis that points up, so the reading on an axis
 * grows when that side of the board is raised.
 */
constexpr int AXIS_RIGHT = 1;   // sensor Y points to the left of the screen
constexpr int SIGN_RIGHT = -1;
constexpr int AXIS_UP = 0;      // sensor X points to the bottom of the screen
constexpr int SIGN_UP = -1;

enum Style { STYLE_MODERN = 0, STYLE_CLASSIC = 1 };

struct Ui {
    lv_obj_t *root;
    lv_obj_t *flat;             // flat-mode content
    lv_obj_t *edge;             // edge-mode content
    lv_obj_t *num;              // large angle
    lv_obj_t *sub;              // axes, "Level" or a message
    lv_obj_t *edge_box;         // edge-mode readout, turned so it reads upright
    lv_obj_t *edge_num;
    lv_obj_t *edge_sub;
    /* modern */
    lv_obj_t *a_ring_mov;
    lv_obj_t *a_horizon;        // full-size object that draws the horizon
    /* classic */
    lv_obj_t *b_bubble;
    lv_obj_t *b_target;
    lv_obj_t *b_vbubble;
    lv_obj_t *b_hbubble;
    lv_obj_t *b_etube[2];       // edge mode: lying along the screen, standing along it
    lv_obj_t *b_ebubble[2];
    lv_obj_t *b_marks[8];
};

Ui s_ui;
lv_timer_t *s_timer;
Style s_style;
bool s_imu_ok;
bool s_have_sample;
bool s_edge_mode;
float s_right, s_up, s_z;       // filtered acceleration in g, screen axes, before calibration
float s_off_right, s_off_up;    // calibration zero, g
float s_wake_x, s_wake_y;       // tilt at the last activity trigger, degrees
float s_roll;                   // edge mode: rotation of the screen from upright, degrees (counterclockwise)
int s_quarter;                  // edge mode: which edge stands on the surface, quarter turns from upright
uint32_t s_msg_until;           // tick until which `sub` shows a message

void build_content();

float deg(float rad)
{
    return rad * 180.0f / static_cast<float>(M_PI);
}

float clampf(float v, float lim)
{
    return v > lim ? lim : (v < -lim ? -lim : v);
}

void load_cal()
{
    s_off_right = phone_pref_get("lvl_ox", 0) / LSB_PER_G;
    s_off_up = phone_pref_get("lvl_oy", 0) / LSB_PER_G;
}

void save_cal(float right, float up)
{
    s_off_right = right;
    s_off_up = up;
    phone_pref_set("lvl_ox", static_cast<int>(lroundf(right * LSB_PER_G)));
    phone_pref_set("lvl_oy", static_cast<int>(lroundf(up * LSB_PER_G)));
}

void show_message(const char *text)
{
    lv_obj_t *l = s_edge_mode ? s_ui.edge_sub : s_ui.sub;
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, lv_color_hex(COLOR_ERROR), 0);
    s_msg_until = lv_tick_get() + MSG_MS;
}

bool message_shown()
{
    return s_msg_until && lv_tick_elaps(s_msg_until) > 0x80000000u;   // now before s_msg_until
}

/* "+1.2°" / "-0.4°" */
void fmt_signed(char *out, size_t n, float v)
{
    const int t = static_cast<int>(lroundf(v * 10));
    snprintf(out, n, "%c%d.%d°", t < 0 ? '-' : '+', abs(t) / 10, abs(t) % 10);
}

/*
 * Setters that do nothing when the value does not change. Every style or text set invalidates the
 * object (and a position set through lv_obj_align its layout), and the timer runs 25 times a second:
 * setting the background of the root each time would redraw the whole screen 25 times a second.
 */
void set_text(lv_obj_t *l, const char *text)
{
    if (strcmp(lv_label_get_text(l), text) != 0) {
        lv_label_set_text(l, text);
    }
}

void set_text_color(lv_obj_t *o, uint32_t color)
{
    const lv_color_t c = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_text_color(o, LV_PART_MAIN), c)) {
        lv_obj_set_style_text_color(o, c, 0);
    }
}

void set_bg_color(lv_obj_t *o, uint32_t color)
{
    const lv_color_t c = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_bg_color(o, LV_PART_MAIN), c)) {
        lv_obj_set_style_bg_color(o, c, 0);
    }
}

void set_border_color(lv_obj_t *o, uint32_t color)
{
    const lv_color_t c = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_border_color(o, LV_PART_MAIN), c)) {
        lv_obj_set_style_border_color(o, c, 0);
    }
}

/* Offset from the center: the objects that move were centered when built (lv_obj_center), and
 * lv_obj_set_pos skips an unchanged position, where lv_obj_align would refresh the layout each time */
void move(lv_obj_t *o, float x, float y)
{
    lv_obj_set_pos(o, lroundf(x), lroundf(y));
}

void set_sub(lv_obj_t *l, const char *text, uint32_t color)
{
    if (message_shown()) {
        return;
    }
    s_msg_until = 0;
    set_text(l, text);
    set_text_color(l, color);
}

void set_root_bg(uint32_t color)
{
    set_bg_color(s_ui.root, color);
}

void update_flat(float tx, float ty, float tilt)
{
    const bool level = fabsf(tx) < LEVEL_TOL_DEG && fabsf(ty) < LEVEL_TOL_DEG;
    char x[16], y[16], line[48];
    fmt_signed(x, sizeof(x), tx);
    fmt_signed(y, sizeof(y), ty);
    snprintf(line, sizeof(line), "X  %s      Y  %s", x, y);

    if (s_style == STYLE_MODERN) {
        /* The moving ring goes to the lower side; screen y grows downward */
        float dx = -tx / FULL_SCALE_DEG * A_TRAVEL;
        float dy = ty / FULL_SCALE_DEG * A_TRAVEL;
        const float r = sqrtf(dx * dx + dy * dy);
        if (r > A_TRAVEL) {
            dx *= A_TRAVEL / r;
            dy *= A_TRAVEL / r;
        }
        move(s_ui.a_ring_mov, dx, dy);
        char num[16];
        snprintf(num, sizeof(num), "%d°", static_cast<int>(lroundf(tilt)));
        set_text(s_ui.num, num);
        set_root_bg(level ? A_LEVEL_BG : A_BG);
        set_sub(s_ui.sub, level ? T("Cân bằng", "Level") : line, level ? A_FG : A_SUB);
        return;
    }

    /* Classic: the bubbles go to the higher side */
    float bx = tx / FULL_SCALE_DEG * B_DIAL_TRAVEL;
    float by = -ty / FULL_SCALE_DEG * B_DIAL_TRAVEL;
    const float r = sqrtf(bx * bx + by * by);
    if (r > B_DIAL_TRAVEL) {
        bx *= B_DIAL_TRAVEL / r;
        by *= B_DIAL_TRAVEL / r;
    }
    move(s_ui.b_bubble, bx, by);
    const int vt = B_VTUBE_H / 2 - 20 - 26;
    move(s_ui.b_vbubble, 0, clampf(-ty / FULL_SCALE_DEG, 1) * vt);
    const int ht = B_HTUBE_W / 2 - 20 - 26;
    move(s_ui.b_hbubble, clampf(tx / FULL_SCALE_DEG, 1) * ht, 0);

    const uint32_t mark = level ? B_MARK_LEVEL : B_MARK;
    set_border_color(s_ui.b_target, mark);
    for (int i = 0; i < 4; i++) {
        set_bg_color(s_ui.b_marks[i], mark);
    }
    const int t10 = static_cast<int>(lroundf(tilt * 10));
    char num[16];
    snprintf(num, sizeof(num), "%d.%d°", t10 / 10, t10 % 10);
    set_text(s_ui.num, num);
    set_text_color(s_ui.num, level ? B_MARK_LEVEL : B_TEXT);
    set_sub(s_ui.sub, level ? T("Cân bằng", "Level") : line, level ? B_MARK_LEVEL : B_SUB);
}

float wrap180(float a)
{
    while (a > 180.0f) {
        a -= 360.0f;
    }
    while (a < -180.0f) {
        a += 360.0f;
    }
    return a;
}

/* Turn the readout so it reads upright when the board stands on another edge */
void set_quarter(int q)
{
    s_quarter = q;
    /* Only the small readout is turned: a turned object is drawn through a layer of its own size,
     * redrawn whenever something inside it changes */
    lv_obj_set_style_transform_rotation(s_ui.edge_box, q * 900, 0);
    if (s_style == STYLE_CLASSIC) {
        /* The vial lies along the edge on the surface, above the readout as seen upright */
        static const lv_flex_flow_t flow[4] = {
            LV_FLEX_FLOW_COLUMN, LV_FLEX_FLOW_ROW_REVERSE, LV_FLEX_FLOW_COLUMN_REVERSE, LV_FLEX_FLOW_ROW
        };
        lv_obj_set_flex_flow(s_ui.edge, flow[q]);
        lv_obj_set_flex_align(s_ui.edge, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_flag(s_ui.b_etube[0], LV_OBJ_FLAG_HIDDEN, q % 2 != 0);
        lv_obj_set_flag(s_ui.b_etube[1], LV_OBJ_FLAG_HIDDEN, q % 2 == 0);
    }
}

/* roll: angle of the lower edge, positive when its right end is higher; full: screen rotation */
void update_edge(float roll, float full)
{
    const bool level = fabsf(roll) < LEVEL_TOL_DEG;
    const int t10 = static_cast<int>(lroundf(fabsf(roll) * 10));
    if (s_style == STYLE_MODERN) {
        if (fabsf(full - s_roll) > 0.1f) {        /* the whole content area is redrawn */
            s_roll = full;
            lv_obj_invalidate(s_ui.a_horizon);
        }
        char num[16];
        snprintf(num, sizeof(num), "%d°", static_cast<int>(lroundf(fabsf(roll))));
        set_text(s_ui.edge_num, num);
        set_root_bg(level ? A_LEVEL_BG : A_BG);
        set_sub(s_ui.edge_sub, level ? T("Cân bằng", "Level") : T("Đo cạnh", "Edge"), level ? A_FG : A_SUB);
        return;
    }
    s_roll = full;
    /* The bubble goes to the higher end of the edge. The world's "right" on the screen is the screen's
     * right turned clockwise by the quarter turns: right, down, left, up */
    const float k = clampf(roll / FULL_SCALE_DEG, 1) * (B_HTUBE_W / 2 - 20 - 36);
    static const int dir[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };
    move(s_ui.b_ebubble[s_quarter % 2], k * dir[s_quarter][0], k * dir[s_quarter][1]);
    const uint32_t mark = level ? B_MARK_LEVEL : B_MARK;
    for (int i = 4; i < 8; i++) {
        set_bg_color(s_ui.b_marks[i], mark);
    }
    char num[16];
    snprintf(num, sizeof(num), "%d.%d°", t10 / 10, t10 % 10);
    set_text(s_ui.edge_num, num);
    set_text_color(s_ui.edge_num, level ? B_MARK_LEVEL : B_TEXT);
    set_sub(s_ui.edge_sub, level ? T("Cân bằng", "Level") : T("Đo cạnh", "Edge"), level ? B_MARK_LEVEL : B_SUB);
}

void set_edge_mode(bool on)
{
    s_edge_mode = on;
    s_msg_until = 0;
    if (on) {
        lv_obj_add_flag(s_ui.flat, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_ui.edge, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_ui.edge, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_ui.flat, LV_OBJ_FLAG_HIDDEN);
    }
}

void on_timer(lv_timer_t *)
{
    if (!s_ui.root || !s_imu_ok) {
        return;
    }
    bsp_imu_raw_t raw;
    if (bsp_imu_read(&raw) != ESP_OK) {
        return;
    }
    const float right = SIGN_RIGHT * raw.accel[AXIS_RIGHT] / LSB_PER_G;
    const float up = SIGN_UP * raw.accel[AXIS_UP] / LSB_PER_G;
    const float z = raw.accel[2] / LSB_PER_G;
    if (!s_have_sample) {
        s_right = right;
        s_up = up;
        s_z = z;
        s_have_sample = true;
    } else {
        s_right += (right - s_right) * SMOOTHING;
        s_up += (up - s_up) * SMOOTHING;
        s_z += (z - s_z) * SMOOTHING;
    }

    const float gx = s_right - s_off_right;
    const float gy = s_up - s_off_up;
    const float tilt_x = deg(atan2f(gx, sqrtf(gy * gy + s_z * s_z)));   // right side up: positive
    const float tilt_y = deg(atan2f(gy, sqrtf(gx * gx + s_z * s_z)));   // top side up: positive
    const float tilt = deg(atan2f(sqrtf(gx * gx + gy * gy), fabsf(s_z)));

    /* Edge mode uses the raw reading: the calibration is for the board lying flat */
    const float raw_tilt = deg(atan2f(sqrtf(s_right * s_right + s_up * s_up), fabsf(s_z)));
    if (!s_edge_mode && raw_tilt > EDGE_ON_DEG) {
        set_edge_mode(true);
    } else if (s_edge_mode && raw_tilt < EDGE_OFF_DEG) {
        set_edge_mode(false);
    }

    if (s_edge_mode) {
        /* Rotation of the screen about its normal, 0 with the top up, positive counterclockwise. The
         * edge on the surface is the nearest quarter turn; it changes only 5 degrees past the diagonal,
         * so the readout does not flip back and forth there. */
        const float full = deg(atan2f(s_right, s_up));
        if (fabsf(wrap180(full - 90.0f * s_quarter)) > 50.0f) {
            set_quarter((static_cast<int>(lroundf(full / 90.0f)) % 4 + 4) % 4);
        }
        update_edge(wrap180(full - 90.0f * s_quarter), full);
    } else {
        update_flat(tilt_x, tilt_y, tilt);
    }

    /* Moving the board is using the app: keep the screen on, unless it is locked */
    if (fabsf(tilt_x - s_wake_x) > WAKE_DEG || fabsf(tilt_y - s_wake_y) > WAKE_DEG) {
        s_wake_x = tilt_x;
        s_wake_y = tilt_y;
        if (!phone_lock_is_locked() && lv_obj_get_screen(s_ui.root) == lv_screen_active()) {
            lv_display_trigger_activity(nullptr);
        }
    }
}

void on_calibrate(lv_event_t *)
{
    if (!s_imu_ok || !s_have_sample) {
        return;
    }
    const float tilt = deg(atan2f(sqrtf(s_right * s_right + s_up * s_up), fabsf(s_z)));
    if (s_edge_mode || tilt > CAL_MAX_DEG) {
        show_message(T("Hãy đặt máy nằm phẳng", "Lay the board flat first"));
        return;
    }
    save_cal(s_right, s_up);
}

void on_reset(lv_event_t *)
{
    save_cal(0, 0);
}

void on_style(lv_event_t *e)
{
    const Style st = static_cast<Style>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    if (st == s_style) {
        return;
    }
    s_style = st;
    phone_pref_set("lvl_style", st);
    /* Rebuilding deletes the button that sent this event: do it after the event */
    lv_async_call([](void *) {
        if (s_ui.root) {
            build_content();
        }
    }, nullptr);
}

/* ---- building blocks ---- */

lv_obj_t *box(lv_obj_t *parent, int w, int h, uint32_t bg, int radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_remove_flag(o, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return o;
}

lv_obj_t *ring(lv_obj_t *parent, int d, int width, uint32_t color)
{
    lv_obj_t *o = box(parent, d, d, 0, LV_RADIUS_CIRCLE);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, width, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(color), 0);
    lv_obj_center(o);
    return o;
}

lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}

/* A column of centered children, `w` wide, as tall as its content; turns about its center */
lv_obj_t *column(lv_obj_t *parent, int32_t w)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_transform_pivot_x(o, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(o, LV_PCT(50), 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

/* A column that fills the free height and centers its children */
lv_obj_t *page(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_width(o, LV_PCT(100));
    lv_obj_set_flex_grow(o, 1);
    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

/* Tick marks of the round vial, every 10 degrees, longer every 45 */
void on_draw_ticks(lv_event_t *e)
{
    lv_obj_t *o = static_cast<lv_obj_t *>(lv_event_get_target(e));
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    const float cx = (a.x1 + a.x2) / 2.0f, cy = (a.y1 + a.y2) / 2.0f;
    const float r1 = (a.x2 - a.x1) / 2.0f;
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = lv_color_hex(B_MARK);
    d.opa = LV_OPA_70;
    for (int deg10 = 0; deg10 < 360; deg10 += 10) {
        const bool big = deg10 % 45 == 0;
        const float r0 = r1 - (big ? 18 : 9);
        const float t = deg10 * static_cast<float>(M_PI) / 180.0f;
        d.width = big ? 3 : 2;
        d.p1.x = lroundf(cx + r0 * cosf(t));
        d.p1.y = lroundf(cy + r0 * sinf(t));
        d.p2.x = lroundf(cx + r1 * cosf(t));
        d.p2.y = lroundf(cy + r1 * sinf(t));
        lv_draw_line(lv_event_get_layer(e), &d);
    }
}

/* Modern edge mode: the horizon line through the middle, the part below it lightly filled */
void on_draw_horizon(lv_event_t *e)
{
    lv_obj_t *o = static_cast<lv_obj_t *>(lv_event_get_target(e));
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    const float cx = (a.x1 + a.x2) / 2.0f, cy = (a.y1 + a.y2) / 2.0f;
    /* The board turned counterclockwise by s_roll: the true horizontal appears turned clockwise,
     * a positive angle with screen y downward */
    const float t = s_roll * static_cast<float>(M_PI) / 180.0f;
    const float L = 1200.0f;
    const float ux = cosf(t), uy = sinf(t);         // along the line
    const float nx = -uy, ny = ux;                  // toward the lower side
    auto pt = [](float x, float y) {
        lv_point_precise_t p;
        p.x = static_cast<lv_value_precise_t>(lroundf(x));
        p.y = static_cast<lv_value_precise_t>(lroundf(y));
        return p;
    };
    const lv_point_precise_t p1 = pt(cx - L * ux, cy - L * uy);
    const lv_point_precise_t p2 = pt(cx + L * ux, cy + L * uy);
    const lv_point_precise_t p3 = pt(p2.x + L * nx, p2.y + L * ny);
    const lv_point_precise_t p4 = pt(p1.x + L * nx, p1.y + L * ny);

    lv_draw_triangle_dsc_t tri;
    lv_draw_triangle_dsc_init(&tri);
    tri.color = lv_color_hex(A_FG);
    tri.opa = 36;
    tri.p[0] = p1;
    tri.p[1] = p2;
    tri.p[2] = p3;
    lv_draw_triangle(lv_event_get_layer(e), &tri);
    tri.p[1] = p3;
    tri.p[2] = p4;
    lv_draw_triangle(lv_event_get_layer(e), &tri);

    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = lv_color_hex(A_FG);
    d.width = 3;
    d.p1 = p1;
    d.p2 = p2;
    lv_draw_line(lv_event_get_layer(e), &d);
}

/* A straight vial: brass frame, liquid, two marks around the middle, a bubble */
lv_obj_t *tube(lv_obj_t *parent, int len, int thick, bool vertical, lv_obj_t **marks, lv_obj_t **bubble)
{
    const int w = vertical ? thick : len, h = vertical ? len : thick;
    lv_obj_t *frame = box(parent, w, h, B_BRASS, thick / 2);
    lv_obj_t *liq = box(frame, w - 16, h - 16, B_LIQUID, (thick - 16) / 2);
    lv_obj_center(liq);
    const int gap = thick - 16 + 6;      // the marks leave room for the bubble
    for (int i = 0; i < 2; i++) {
        marks[i] = box(liq, vertical ? thick - 16 : 2, vertical ? 2 : thick - 16, B_MARK, 0);
        lv_obj_align(marks[i], LV_ALIGN_CENTER, vertical ? 0 : (i ? gap / 2 : -gap / 2), vertical ? (i ? gap / 2 : -gap / 2) : 0);
    }
    const int bl = thick - 16 + 2, bt = thick - 24;     // bubble length along the tube, thickness
    *bubble = box(liq, vertical ? bt : bl, vertical ? bl : bt, B_BUBBLE, bt / 2);
    lv_obj_set_style_bg_opa(*bubble, LV_OPA_80, 0);
    lv_obj_center(*bubble);
    return frame;
}

void style_button(lv_obj_t *b, uint32_t bg, lv_opa_t opa, uint32_t fg)
{
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(b, opa, 0);
    lv_obj_set_style_text_color(b, lv_color_hex(fg), 0);
}

lv_obj_t *button(lv_obj_t *parent, const char *text, int h, lv_event_cb_t cb, void *user)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_height(b, h);
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_hor(b, 16, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

/* ---- the two looks ---- */

void build_modern(lv_obj_t *root)
{
    /* flat */
    lv_obj_t *flat = page(root);
    s_ui.flat = flat;
    lv_obj_t *dial = box(flat, LV_PCT(100), A_RING_D + 2 * A_TRAVEL, 0, 0);
    lv_obj_set_style_bg_opa(dial, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(dial, LV_OBJ_FLAG_OVERFLOW_VISIBLE);     /* the moving ring may pass the side padding */
    s_ui.a_ring_mov = box(dial, A_RING_D, A_RING_D, A_FG, LV_RADIUS_CIRCLE);
    lv_obj_set_style_bg_opa(s_ui.a_ring_mov, 40, 0);
    lv_obj_center(s_ui.a_ring_mov);
    ring(dial, A_RING_D, 4, A_FG);
    s_ui.num = label(dial, &phone_font_level_96, A_FG, "0°");
    lv_obj_center(s_ui.num);
    s_ui.sub = label(flat, phone_font_by_size(24), A_SUB, "");

    /* edge: the horizon is drawn on an object that covers the whole content area */
    lv_obj_t *edge = page(root);
    s_ui.edge = edge;
    lv_obj_add_flag(edge, LV_OBJ_FLAG_HIDDEN);
    s_ui.a_horizon = box(edge, LV_PCT(100), LV_PCT(100), 0, 0);
    lv_obj_set_style_bg_opa(s_ui.a_horizon, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s_ui.a_horizon, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_add_event_cb(s_ui.a_horizon, on_draw_horizon, LV_EVENT_DRAW_MAIN, nullptr);
    s_ui.edge_box = column(edge, LV_SIZE_CONTENT);
    s_ui.edge_num = label(s_ui.edge_box, &phone_font_level_96, A_FG, "0°");
    s_ui.edge_sub = label(s_ui.edge_box, phone_font_by_size(24), A_SUB, "");
}

void build_classic(lv_obj_t *root)
{
    /* flat: the round vial with the Y vial beside it, the X vial under them */
    lv_obj_t *flat = page(root);
    s_ui.flat = flat;
    lv_obj_t *row = lv_obj_create(flat);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), B_DIAL_D);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *dial = box(row, B_DIAL_D, B_DIAL_D, B_FRAME, LV_RADIUS_CIRCLE);
    lv_obj_t *brass = box(dial, B_DIAL_D - 20, B_DIAL_D - 20, B_BRASS, LV_RADIUS_CIRCLE);
    lv_obj_center(brass);
    lv_obj_t *liq = box(dial, B_LIQUID_D, B_LIQUID_D, B_LIQUID, LV_RADIUS_CIRCLE);
    lv_obj_center(liq);
    lv_obj_add_event_cb(liq, on_draw_ticks, LV_EVENT_DRAW_MAIN_END, nullptr);
    ring(liq, B_LIQUID_D / 2, 2, B_MARK);
    lv_obj_set_style_border_opa(lv_obj_get_child(liq, -1), LV_OPA_40, 0);
    s_ui.b_target = ring(liq, B_BUBBLE_D + 16, 3, B_MARK);
    s_ui.b_bubble = box(liq, B_BUBBLE_D, B_BUBBLE_D, B_BUBBLE, LV_RADIUS_CIRCLE);
    lv_obj_set_style_bg_opa(s_ui.b_bubble, LV_OPA_80, 0);
    lv_obj_center(s_ui.b_bubble);
    lv_obj_t *shine = box(s_ui.b_bubble, 16, 16, 0xFFFFFF, LV_RADIUS_CIRCLE);
    lv_obj_align(shine, LV_ALIGN_CENTER, -10, -10);

    tube(row, B_VTUBE_H, B_TUBE_T, true, &s_ui.b_marks[0], &s_ui.b_vbubble);
    tube(flat, B_HTUBE_W, B_TUBE_T, false, &s_ui.b_marks[2], &s_ui.b_hbubble);

    lv_obj_t *nums = lv_obj_create(flat);
    lv_obj_remove_style_all(nums);
    lv_obj_set_size(nums, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(nums, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(nums, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    s_ui.num = label(nums, &phone_font_level_64, B_TEXT, "0.0°");
    s_ui.sub = label(nums, phone_font_by_size(20), B_SUB, "");

    /* edge: one long vial */
    lv_obj_t *edge = page(root);
    s_ui.edge = edge;
    lv_obj_add_flag(edge, LV_OBJ_FLAG_HIDDEN);
    s_ui.b_etube[0] = tube(edge, B_HTUBE_W, B_EDGE_TUBE_T, false, &s_ui.b_marks[4], &s_ui.b_ebubble[0]);
    s_ui.b_etube[1] = tube(edge, B_HTUBE_W, B_EDGE_TUBE_T, true, &s_ui.b_marks[6], &s_ui.b_ebubble[1]);
    s_ui.edge_box = column(edge, LV_SIZE_CONTENT);
    s_ui.edge_num = label(s_ui.edge_box, &phone_font_level_64, B_TEXT, "0.0°");
    s_ui.edge_sub = label(s_ui.edge_box, phone_font_by_size(20), B_SUB, "");
}

void build_content()
{
    lv_obj_t *root = s_ui.root;
    lv_obj_clean(root);
    s_ui = Ui{};
    s_ui.root = root;
    s_msg_until = 0;
    s_roll = 0;
    const bool modern = s_style == STYLE_MODERN;
    set_root_bg(modern ? A_BG : B_BG);

    /* header: title and the look picker */
    lv_obj_t *head = lv_obj_create(root);
    lv_obj_remove_style_all(head);
    lv_obj_set_size(head, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(head, LV_OBJ_FLAG_SCROLLABLE);
    label(head, phone_font_by_size(24), modern ? A_FG : B_TEXT, T("Thước thủy", "Level"));
    lv_obj_t *seg = box(head, LV_SIZE_CONTENT, LV_SIZE_CONTENT, modern ? A_FG : B_BUTTON, 22);
    lv_obj_set_style_bg_opa(seg, modern ? 36 : LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(seg, 3, 0);
    lv_obj_set_flex_flow(seg, LV_FLEX_FLOW_ROW);
    const char *names[2] = { T("Hiện đại", "Modern"), T("Cổ điển", "Classic") };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *b = button(seg, names[i], 38, on_style, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_set_style_text_font(b, phone_font_by_size(18), 0);
        const bool on = i == s_style;
        if (modern) {
            style_button(b, A_FG, on ? LV_OPA_COVER : LV_OPA_TRANSP, on ? A_BG : A_FG);
        } else {
            style_button(b, B_BRASS, on ? LV_OPA_COVER : LV_OPA_TRANSP, on ? B_BG : B_TEXT);
        }
    }

    if (modern) {
        build_modern(root);
    } else {
        build_classic(root);
    }

    /* buttons */
    lv_obj_t *btns = lv_obj_create(root);
    lv_obj_remove_style_all(btns);
    lv_obj_set_size(btns, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 14, 0);
    lv_obj_t *cal = button(btns, T("Hiệu chỉnh", "Calibrate"), 56, on_calibrate, nullptr);
    lv_obj_t *rst = button(btns, T("Đặt lại", "Reset"), 56, on_reset, nullptr);
    for (lv_obj_t *b : { cal, rst }) {
        lv_obj_set_flex_grow(b, 1);
        lv_obj_set_style_text_font(b, phone_font_by_size(20), 0);
    }
    if (modern) {
        style_button(cal, A_FG, 36, A_FG);
        style_button(rst, A_FG, 36, A_FG);
    } else {
        style_button(cal, B_BRASS, LV_OPA_COVER, B_BG);
        style_button(rst, B_BUTTON, LV_OPA_COVER, B_TEXT);
    }

    set_edge_mode(s_edge_mode);
    set_quarter(s_quarter);
    if (!s_imu_ok) {
        show_message(T("Không thấy cảm biến IMU", "IMU not found"));   /* stays: the timer does nothing */
    }
}

void build_ui()
{
    s_have_sample = false;
    s_edge_mode = false;
    s_quarter = 0;
    s_wake_x = s_wake_y = 0;
    s_style = phone_pref_get("lvl_style", STYLE_MODERN) == STYLE_CLASSIC ? STYLE_CLASSIC : STYLE_MODERN;

    lv_obj_t *root = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(root, phone_font_by_size(20), 0);
    lv_obj_set_style_pad_hor(root, 20, 0);
    lv_obj_set_style_pad_top(root, 16, 0);
    lv_obj_set_style_pad_bottom(root, 52, 0);     /* the buttons stay above the navigation bar */
    lv_obj_set_style_pad_row(root, 12, 0);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(root, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(root, [](lv_event_t *) {
        s_ui = Ui{};
        if (s_timer) {
            lv_timer_delete(s_timer);
            s_timer = nullptr;
        }
    }, LV_EVENT_DELETE, nullptr);
    s_ui.root = root;
    build_content();
}

} // namespace

namespace esp_brookesia::apps {

PhoneLevel *PhoneLevel::requestInstance()
{
    if (_instance == nullptr) {
        _instance = new PhoneLevel();
    }
    return _instance;
}

PhoneLevel::PhoneLevel():
    App(phone_tr("Thước thủy", "Level"), &phone_level_icon, true, true, phone_nav_bar())
{
}

PhoneLevel::~PhoneLevel()
{
}

bool PhoneLevel::run()
{
    s_imu_ok = bsp_imu_init() == ESP_OK;
    load_cal();
    build_ui();
    if (!s_timer) {
        s_timer = lv_timer_create(on_timer, PERIOD_MS, nullptr);
    }
    return true;
}

bool PhoneLevel::back()
{
    return notifyCoreClosed();
}

ESP_UTILS_REGISTER_PLUGIN_WITH_CONSTRUCTOR(systems::base::App, PhoneLevel, APP_NAME, []()
{
    return std::shared_ptr<PhoneLevel>(PhoneLevel::requestInstance(), [](PhoneLevel * p) {});
})

} // namespace esp_brookesia::apps
