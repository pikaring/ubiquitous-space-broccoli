// The SDK builds with -D_TIME_H_, which suppresses <time.h>. Some toolchains
// (e.g. our local one) then leave time_t undefined, so we pull it in from
// <sys/types.h>. Other build environments (e.g. CloudPebble) instead pass
// -Dtime_t=long, making time_t a predefined macro — including <sys/types.h>
// there would redeclare it and fail with "two or more data types in
// declaration specifiers". Only include it when time_t is not already defined.
#ifndef time_t
#include <sys/types.h>
#endif
#include <pebble.h>

// ---------------------------------------------------------------------------
// CycleHR - cycling watchface
//   top    : weather (icon / temperature / conditions)
//   middle : time, AM/PM, date
//   below  : current heart rate (bpm)
//   bottom : last 60 minutes of HR as 1-minute zone-colored bars + Z1-Z5 legend
//
// Round displays (Pebble Round 2 = gabbro, 260x260) get a cyberpunk layout in which
// the heart rate IS the circumference:
//   outer ring  : current HR as a 270-degree gauge, split into the five zones
//   middle ring : the last 60 minutes of HR as 60 radial bars, one per minute,
//                 placed at the matching minute of the clock face
//   inside      : weather, clock (with a magenta "glitch" shadow), date, HR number
// ---------------------------------------------------------------------------

#define HISTORY_LEN 60

// HR zones derived from max HR (simple %max model). The max HR defaults to
// 190 but is overridden from the config screen (220 - age). Zone thresholds
// are computed at runtime from s_max_hr.
#define DEFAULT_MAX_HR 190
#define ZONE2_MIN (s_max_hr * 60 / 100)
#define ZONE3_MIN (s_max_hr * 70 / 100)
#define ZONE4_MIN (s_max_hr * 80 / 100)
#define ZONE5_MIN (s_max_hr * 90 / 100)

// Chart vertical scale
#define CHART_HR_MIN 50
#define CHART_HR_MAX (s_max_hr)

// Time format (from config): 0=follow watch, 1=12h (AM/PM), 2=24h
enum {
  TIME_FORMAT_SYSTEM = 0,
  TIME_FORMAT_12H,
  TIME_FORMAT_24H,
};

// How often the HR sensor should sample while this face is open (seconds)
#define HR_SAMPLE_PERIOD_SEC 15

// Persistence keys
#define PERSIST_KEY_HISTORY     1
#define PERSIST_KEY_HEAD        2
#define PERSIST_KEY_SAVED_AT    3
#define PERSIST_KEY_MAX_HR      4
#define PERSIST_KEY_TIME_FORMAT 5

// Weather icon ids (must match src/pkjs/index.js)
enum {
  ICON_SUN = 0,
  ICON_PART_CLOUD,
  ICON_CLOUD,
  ICON_RAIN,
  ICON_SNOW,
  ICON_THUNDER,
};

static Window *s_window;
static Layer *s_bg_layer;          // separator lines
static Layer *s_weather_icon_layer;
static TextLayer *s_temp_layer;
static TextLayer *s_cond_layer;
static TextLayer *s_time_layer;
static TextLayer *s_ampm_layer;
static TextLayer *s_date_layer;
static TextLayer *s_hr_label_layer;
static Layer *s_heart_layer;
static TextLayer *s_hr_value_layer;
static TextLayer *s_hr_unit_layer;
static TextLayer *s_zones_label_layer;
static Layer *s_chart_layer;
static Layer *s_legend_layer;
static TextLayer *s_time_shadow_layer;  // round: magenta copy behind the clock

static char s_time_buf[8];
static char s_ampm_buf[4];
static char s_date_buf[12];
static char s_hr_buf[12];
static char s_temp_buf[8];
static char s_cond_buf[16];

static int s_weather_icon = ICON_SUN;
static bool s_weather_valid = false;
static int s_current_hr = 0;

// User settings (config screen)
static int s_max_hr = DEFAULT_MAX_HR;
static int s_time_format = TIME_FORMAT_SYSTEM;

static GFont s_font_time;   // large Orbitron for the clock
static GFont s_font_hr;     // medium Orbitron for the HR number
static GFont s_font_label_12;  // Saira SemiCondensed labels
static GFont s_font_label_14;
static GFont s_font_label_18;
static GFont s_font_label_24;
static GFont s_font_label_sm; // small-label font in use (14 emery / 12 diorite)
static bool s_blink = false;
static int s_cur_min = 0;     // minute of the hour; places the newest bar on the 60-minute ring

// Circular buffer of 1-minute HR samples; s_head is the next write slot,
// so oldest sample is s_history[s_head] and newest is s_history[s_head-1].
static uint8_t s_history[HISTORY_LEN];
static int s_head = 0;

// Section boundaries computed from the display size in prv_window_load
#if !defined(PBL_ROUND)
static int s_sep_y[3];
#endif

// --- HR helpers -------------------------------------------------------------

#if !defined(PBL_ROUND)
static GColor prv_zone_color(int hr) {
#if defined(PBL_COLOR)
  if (hr >= ZONE5_MIN) return GColorRed;
  if (hr >= ZONE4_MIN) return GColorYellow;
  if (hr >= ZONE3_MIN) return GColorGreen;
  if (hr >= ZONE2_MIN) return GColorBlueMoon;
  return GColorLightGray;
#else
  (void)hr;
  return GColorWhite;
#endif
}
#endif

#if defined(PBL_ROUND)
static int prv_zone_index(int hr) {
  if (hr >= ZONE5_MIN) return 4;
  if (hr >= ZONE4_MIN) return 3;
  if (hr >= ZONE3_MIN) return 2;
  if (hr >= ZONE2_MIN) return 1;
  return 0;
}
#endif

#if defined(PBL_ROUND)
// Cyberpunk palette. Bright neon for what is active, dim tints for the rest.
static GColor prv_neon(int zone) {
  switch (zone) {
    case 0:  return GColorVividViolet;
    case 1:  return GColorCyan;
    case 2:  return GColorBrightGreen;
    case 3:  return GColorYellow;
    default: return GColorFashionMagenta;
  }
}

static GColor prv_dim(int zone) {
  switch (zone) {
    case 0:  return GColorImperialPurple;
    case 1:  return GColorCobaltBlue;
    case 2:  return GColorDarkGreen;
    case 3:  return GColorArmyGreen;
    default: return GColorBulgarianRose;
  }
}
#endif

// Redraw what shows the HR history and zones: the chart and legend on rectangular
// displays, the whole ring face on round ones.
static void prv_refresh_graphs(void) {
#if defined(PBL_ROUND)
  if (s_bg_layer) layer_mark_dirty(s_bg_layer);
#else
  if (s_chart_layer) layer_mark_dirty(s_chart_layer);
  if (s_legend_layer) layer_mark_dirty(s_legend_layer);
#endif
}

#if defined(PBL_ROUND)
static void prv_round_update_hr_widgets(void) {
  static char zone_buf[16];
  if (s_current_hr > 0) {
    int z = prv_zone_index(s_current_hr);
    snprintf(zone_buf, sizeof(zone_buf), "ZONE %d", z + 1);
    text_layer_set_text_color(s_hr_value_layer, prv_neon(z));
    text_layer_set_text_color(s_zones_label_layer, prv_neon(z));
  } else {
    snprintf(zone_buf, sizeof(zone_buf), "ZONE --");
    text_layer_set_text_color(s_hr_value_layer, GColorFashionMagenta);
    text_layer_set_text_color(s_zones_label_layer, GColorFashionMagenta);
  }
  text_layer_set_text(s_zones_label_layer, zone_buf);

  // status line in the gap at the bottom of the gauge
  layer_set_hidden(text_layer_get_layer(s_hr_label_layer), false);
  text_layer_set_text_color(s_hr_label_layer,
                            s_current_hr > 0 ? GColorBrightGreen : GColorFashionMagenta);
  text_layer_set_text(s_hr_label_layer, s_current_hr > 0 ? "BIO-LINK OK" : "NO SIGNAL");
}
#endif

static bool prv_hr_accessible(void) {
#if defined(PBL_HEALTH)
  time_t now = time(NULL);
  return health_service_metric_accessible(HealthMetricHeartRateBPM, now - 60, now)
         & HealthServiceAccessibilityMaskAvailable;
#else
  return false;
#endif
}

static int prv_read_current_hr(void) {
#if defined(PBL_HEALTH)
  HealthValue hr = health_service_peek_current_value(HealthMetricHeartRateBPM);
  return (hr > 0) ? (int)hr : 0;
#else
  return 0;
#endif
}

static void prv_update_hr_text(void) {
  if (s_current_hr > 0) {
    snprintf(s_hr_buf, sizeof(s_hr_buf), "%d", s_current_hr);
  } else if (!prv_hr_accessible()) {
    snprintf(s_hr_buf, sizeof(s_hr_buf), "---");
  } else {
    snprintf(s_hr_buf, sizeof(s_hr_buf), "--");
  }
  text_layer_set_text(s_hr_value_layer, s_hr_buf);
#if defined(PBL_ROUND)
  prv_round_update_hr_widgets();
#endif
  prv_refresh_graphs();
}

static void prv_record_sample(void) {
  int hr = s_current_hr;
  if (hr < 0) hr = 0;
  if (hr > 255) hr = 255;
  s_history[s_head] = (uint8_t)hr;
  s_head = (s_head + 1) % HISTORY_LEN;
  prv_refresh_graphs();
}

static void prv_save_history(void) {
  persist_write_data(PERSIST_KEY_HISTORY, s_history, sizeof(s_history));
  persist_write_int(PERSIST_KEY_HEAD, s_head);
  persist_write_int(PERSIST_KEY_SAVED_AT, (int)time(NULL));
}

static void prv_load_history(void) {
  if (persist_exists(PERSIST_KEY_HISTORY)) {
    persist_read_data(PERSIST_KEY_HISTORY, s_history, sizeof(s_history));
    s_head = persist_read_int(PERSIST_KEY_HEAD) % HISTORY_LEN;
    int elapsed_min = (int)((time(NULL) - persist_read_int(PERSIST_KEY_SAVED_AT)) / 60);
    if (elapsed_min >= HISTORY_LEN || elapsed_min < 0) {
      memset(s_history, 0, sizeof(s_history));
      s_head = 0;
    } else {
      // Fill the gap since the face was last open with "no data"
      for (int i = 0; i < elapsed_min; i++) {
        s_history[s_head] = 0;
        s_head = (s_head + 1) % HISTORY_LEN;
      }
    }
  }
}

static void prv_load_settings(void) {
  if (persist_exists(PERSIST_KEY_MAX_HR)) {
    s_max_hr = persist_read_int(PERSIST_KEY_MAX_HR);
  }
  if (s_max_hr < 100 || s_max_hr > 230) s_max_hr = DEFAULT_MAX_HR;
  if (persist_exists(PERSIST_KEY_TIME_FORMAT)) {
    s_time_format = persist_read_int(PERSIST_KEY_TIME_FORMAT);
  }
  if (s_time_format < 0 || s_time_format > TIME_FORMAT_24H) {
    s_time_format = TIME_FORMAT_SYSTEM;
  }
}

static void prv_save_settings(void) {
  persist_write_int(PERSIST_KEY_MAX_HR, s_max_hr);
  persist_write_int(PERSIST_KEY_TIME_FORMAT, s_time_format);
}

// --- time / date -------------------------------------------------------------

static void prv_update_time(void) {
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  s_cur_min = t->tm_min;

  bool h24 = (s_time_format == TIME_FORMAT_24H) ||
             (s_time_format == TIME_FORMAT_SYSTEM && clock_is_24h_style());

  if (h24) {
    strftime(s_time_buf, sizeof(s_time_buf), "%H:%M", t);
    s_ampm_buf[0] = '\0';
  } else {
    strftime(s_time_buf, sizeof(s_time_buf), "%I:%M", t);
    strftime(s_ampm_buf, sizeof(s_ampm_buf), "%p", t);
  }
  text_layer_set_text(s_time_layer, s_time_buf);
  if (s_time_shadow_layer) text_layer_set_text(s_time_shadow_layer, s_time_buf);
  text_layer_set_text(s_ampm_layer, s_ampm_buf);

  strftime(s_date_buf, sizeof(s_date_buf), "%a %d", t);
  for (char *p = s_date_buf; *p; p++) {
    if (*p >= 'a' && *p <= 'z') *p -= 'a' - 'A';
  }
  text_layer_set_text(s_date_layer, s_date_buf);
}

// --- drawing ----------------------------------------------------------------

#if !defined(PBL_ROUND)
static void prv_bg_update_proc(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_stroke_color(ctx, GColorWhite);
  for (int i = 0; i < 3; i++) {
    graphics_draw_line(ctx, GPoint(0, s_sep_y[i]), GPoint(b.size.w, s_sep_y[i]));
  }
}
#endif

static void prv_weather_icon_update_proc(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  GPoint c = GPoint(b.size.w / 2, b.size.h / 2);
  int r = b.size.h / 2 - 2;
  if (!s_weather_valid) return;

  GColor sun = PBL_IF_COLOR_ELSE(GColorYellow, GColorWhite);
  GColor cloud = PBL_IF_COLOR_ELSE(GColorLightGray, GColorWhite);

  switch (s_weather_icon) {
    case ICON_SUN:
      graphics_context_set_fill_color(ctx, sun);
      graphics_fill_circle(ctx, c, r - 3);
      graphics_context_set_stroke_color(ctx, sun);
      for (int a = 0; a < 8; a++) {
        int32_t ang = a * TRIG_MAX_ANGLE / 8;
        GPoint p1 = GPoint(c.x + sin_lookup(ang) * (r - 1) / TRIG_MAX_RATIO,
                           c.y - cos_lookup(ang) * (r - 1) / TRIG_MAX_RATIO);
        GPoint p2 = GPoint(c.x + sin_lookup(ang) * (r + 2) / TRIG_MAX_RATIO,
                           c.y - cos_lookup(ang) * (r + 2) / TRIG_MAX_RATIO);
        graphics_draw_line(ctx, p1, p2);
      }
      break;
    case ICON_PART_CLOUD:
      graphics_context_set_fill_color(ctx, sun);
      graphics_fill_circle(ctx, GPoint(c.x - 3, c.y - 3), r - 4);
      // then draw the cloud over the sun
      __attribute__((fallthrough));
    case ICON_CLOUD:
    case ICON_RAIN:
    case ICON_SNOW:
    case ICON_THUNDER:
      graphics_context_set_fill_color(ctx, cloud);
      graphics_fill_circle(ctx, GPoint(c.x - 4, c.y + 1), r - 5);
      graphics_fill_circle(ctx, GPoint(c.x + 2, c.y - 1), r - 4);
      graphics_fill_rect(ctx, GRect(c.x - 7, c.y + 1, 16, r - 3), 2, GCornersBottom);
      if (s_weather_icon == ICON_RAIN || s_weather_icon == ICON_THUNDER) {
        graphics_context_set_stroke_color(ctx, PBL_IF_COLOR_ELSE(GColorVividCerulean, GColorWhite));
        for (int i = -1; i <= 1; i++) {
          graphics_draw_line(ctx, GPoint(c.x + i * 5, c.y + r - 4), GPoint(c.x + i * 5 - 2, c.y + r));
        }
      } else if (s_weather_icon == ICON_SNOW) {
        graphics_context_set_fill_color(ctx, GColorWhite);
        for (int i = -1; i <= 1; i++) {
          graphics_fill_circle(ctx, GPoint(c.x + i * 5, c.y + r - 2), 1);
        }
      }
      break;
    default:
      break;
  }
}

static void prv_heart_update_proc(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  GPoint c = GPoint(b.size.w / 2, b.size.h / 2 - 1);
#if defined(PBL_ROUND)
  GColor red = GColorFashionMagenta;
#else
  GColor red = PBL_IF_COLOR_ELSE(GColorRed, GColorWhite);
#endif

  // Heart: two circles + filled triangle
  graphics_context_set_fill_color(ctx, red);
  graphics_fill_circle(ctx, GPoint(c.x - 4, c.y - 3), 4);
  graphics_fill_circle(ctx, GPoint(c.x + 4, c.y - 3), 4);
  GPoint tri[3] = {
    {(int16_t)(c.x - 8), (int16_t)(c.y - 1)},
    {(int16_t)(c.x + 8), (int16_t)(c.y - 1)},
    {(int16_t)c.x,       (int16_t)(c.y + 8)},
  };
  GPathInfo info = {.num_points = 3, .points = tri};
  GPath *path = gpath_create(&info);
  gpath_draw_filled(ctx, path);
  gpath_destroy(path);

  // Double pulse arcs: (( heart ))
  // Outer arcs — always visible (thick)
  // Inner arcs — blink on/off every second (thin)
  const int r_outer = b.size.h / 2;
  const int r_inner = r_outer * 3 / 4;
  GRect outer_rect = GRect(c.x - r_outer, c.y - r_outer, r_outer * 2, r_outer * 2);
  GRect inner_rect = GRect(c.x - r_inner, c.y - r_inner, r_inner * 2, r_inner * 2);

  graphics_context_set_stroke_color(ctx, red);
  graphics_context_set_stroke_width(ctx, 2);
  // Outer )  arc (right side)
  graphics_draw_arc(ctx, outer_rect, GOvalScaleModeFitCircle,
                    DEG_TO_TRIGANGLE(45), DEG_TO_TRIGANGLE(135));
  // Outer (  arc (left side)
  graphics_draw_arc(ctx, outer_rect, GOvalScaleModeFitCircle,
                    DEG_TO_TRIGANGLE(225), DEG_TO_TRIGANGLE(315));

  if (s_blink) {
    graphics_context_set_stroke_width(ctx, 1);
    // Inner ) arc (right, blinks)
    graphics_draw_arc(ctx, inner_rect, GOvalScaleModeFitCircle,
                      DEG_TO_TRIGANGLE(45), DEG_TO_TRIGANGLE(135));
    // Inner ( arc (left, blinks)
    graphics_draw_arc(ctx, inner_rect, GOvalScaleModeFitCircle,
                      DEG_TO_TRIGANGLE(225), DEG_TO_TRIGANGLE(315));
  }
}

#if !defined(PBL_ROUND)
static void prv_chart_update_proc(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  GFont small = s_font_label_sm;
  const int axis_h = 16;
  int chart_h = b.size.h - axis_h;

  // bars, oldest on the left
  for (int i = 0; i < HISTORY_LEN; i++) {
    int hr = s_history[(s_head + i) % HISTORY_LEN];
    if (hr <= 0) continue;
    int hgt = (hr - CHART_HR_MIN) * chart_h / (CHART_HR_MAX - CHART_HR_MIN);
    if (hgt < 2) hgt = 2;
    if (hgt > chart_h) hgt = chart_h;
    int x = i * b.size.w / HISTORY_LEN;
    int w = (i + 1) * b.size.w / HISTORY_LEN - x - 1;
    if (w < 1) w = 1;
    graphics_context_set_fill_color(ctx, prv_zone_color(hr));
    graphics_fill_rect(ctx, GRect(x, chart_h - hgt, w, hgt), 0, GCornerNone);
  }

  // baseline + time axis labels
  graphics_context_set_stroke_color(ctx, GColorWhite);
  graphics_draw_line(ctx, GPoint(0, chart_h), GPoint(b.size.w, chart_h));
  graphics_context_set_text_color(ctx, GColorWhite);
  GRect line = GRect(0, chart_h - 2, b.size.w, axis_h);
  graphics_draw_text(ctx, "60m ago", small, line,
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  graphics_draw_text(ctx, "30m", small, line,
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
  graphics_draw_text(ctx, "Now", small, line,
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
}
#endif

#if !defined(PBL_ROUND)
static void prv_legend_update_proc(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  static const char *names[5] = {"Z1", "Z2", "Z3", "Z4", "Z5"};
  // representative HR for each zone picks the matching color
  const int rep_hr[5] = {0, ZONE2_MIN, ZONE3_MIN, ZONE4_MIN, ZONE5_MIN};
  GFont small = s_font_label_sm;

  for (int i = 0; i < 5; i++) {
    int x = i * b.size.w / 5;
    int w = (i + 1) * b.size.w / 5 - x - 2;
    GRect box = GRect(x, 0, w, b.size.h - 1);
    graphics_context_set_fill_color(ctx, prv_zone_color(rep_hr[i]));
    graphics_fill_rect(ctx, box, 0, GCornerNone);
    graphics_context_set_text_color(ctx, GColorBlack);
    graphics_draw_text(ctx, names[i], small,
                       GRect(box.origin.x, box.origin.y - 3, box.size.w, box.size.h),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
  }
}
#endif

#if defined(PBL_ROUND)
// --- round layout ---------------------------------------------------------------

static int prv_isqrt(int n) {
  int x = 0;
  while ((x + 1) * (x + 1) <= n) x++;
  return x;
}

// Point at `angle` (clockwise from 12 o'clock) and distance r from c
static GPoint prv_polar(GPoint c, int32_t angle, int r) {
  return GPoint(c.x + sin_lookup(angle) * r / TRIG_MAX_RATIO,
                c.y - cos_lookup(angle) * r / TRIG_MAX_RATIO);
}

// Fill an arc of a ring. Degrees run clockwise from 12 o'clock and may go past 360:
// the gauge starts at 225 (lower left) and ends at 495, which is 135 (lower right).
static void prv_fill_ring(GContext *ctx, GRect rect, int thickness, int a0, int a1) {
  if (a1 <= a0) return;
  if (a1 > 360) {
    if (a0 < 360) {
      graphics_fill_radial(ctx, rect, GOvalScaleModeFitCircle, thickness,
                           DEG_TO_TRIGANGLE(a0), DEG_TO_TRIGANGLE(360));
    }
    graphics_fill_radial(ctx, rect, GOvalScaleModeFitCircle, thickness,
                         DEG_TO_TRIGANGLE(a0 > 360 ? a0 - 360 : 0), DEG_TO_TRIGANGLE(a1 - 360));
  } else {
    graphics_fill_radial(ctx, rect, GOvalScaleModeFitCircle, thickness,
                         DEG_TO_TRIGANGLE(a0), DEG_TO_TRIGANGLE(a1));
  }
}

// HR -> position on the gauge (225..495 degrees)
static int prv_hr_deg(int hr) {
  const int lo = CHART_HR_MIN, hi = CHART_HR_MAX;
  if (hr < lo) hr = lo;
  if (hr > hi) hr = hi;
  return 225 + 270 * (hr - lo) / (hi - lo);
}

// The whole ring face: scan lines, HUD frame, 60-minute bars, HR gauge, tags
static void prv_ring_update_proc(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  const GPoint c = GPoint(b.size.w / 2, b.size.h / 2);
  const int radius = b.size.w / 2;

  // 1) scan lines, only inside the face
  graphics_context_set_stroke_color(ctx, GColorOxfordBlue);
  graphics_context_set_stroke_width(ctx, 1);
  for (int y = c.y - 84; y <= c.y + 84; y += 6) {
    int dy = y > c.y ? y - c.y : c.y - y;
    int hw = prv_isqrt(90 * 90 - dy * dy);
    graphics_draw_line(ctx, GPoint(c.x - hw, y), GPoint(c.x + hw, y));
  }

  // 2) HUD frame: a thin ring with four magenta corner arcs
  graphics_context_set_stroke_color(ctx, GColorCobaltBlue);
  graphics_draw_circle(ctx, c, 93);
  graphics_context_set_stroke_color(ctx, GColorMagenta);
  graphics_context_set_stroke_width(ctx, 2);
  GRect frame = grect_crop(b, radius - 94);
  for (int k = 0; k < 4; k++) {
    int a = 45 + 90 * k;
    graphics_draw_arc(ctx, frame, GOvalScaleModeFitCircle,
                      DEG_TO_TRIGANGLE(a - 12), DEG_TO_TRIGANGLE(a + 12));
  }

  // 3) the last 60 minutes: one radial bar per minute, at that minute of the clock face.
  //    The newest bar (age 0) is the current minute, drawn in white.
  const int lo = CHART_HR_MIN, hi = CHART_HR_MAX;
  graphics_context_set_stroke_width(ctx, 2);
  for (int age = HISTORY_LEN - 1; age >= 0; age--) {
    int hr = s_history[(s_head - 1 - age + 2 * HISTORY_LEN) % HISTORY_LEN];
    int minute = (s_cur_min - age + 2 * 60) % 60;
    int32_t ang = minute * TRIG_MAX_ANGLE / 60;
    if (hr <= 0) {
      graphics_context_set_stroke_color(ctx, GColorDukeBlue);
      graphics_draw_line(ctx, prv_polar(c, ang, 98), prv_polar(c, ang, 101));
    } else {
      int v = hr < lo ? lo : (hr > hi ? hi : hr);
      int len = 3 + (v - lo) * 14 / (hi - lo);
      graphics_context_set_stroke_color(ctx, age == 0 ? GColorWhite : prv_neon(prv_zone_index(hr)));
      graphics_draw_line(ctx, prv_polar(c, ang, 98), prv_polar(c, ang, 98 + len));
    }
  }

  // 4) the HR gauge around the edge: five zones over 270 degrees. Dim and thin where
  //    the HR has not reached, bright and thick up to the current HR.
  GRect gauge = grect_crop(b, 2);
  const int cur = s_current_hr > 0 ? prv_hr_deg(s_current_hr) : 225;
  const int edge[6] = { CHART_HR_MIN, ZONE2_MIN, ZONE3_MIN, ZONE4_MIN, ZONE5_MIN, CHART_HR_MAX };
  for (int z = 0; z < 5; z++) {
    int a0 = prv_hr_deg(edge[z]);
    int a1 = prv_hr_deg(edge[z + 1]);
    int seg_end = (z == 4) ? a1 : a1 - 2;  // 2-degree gap between zones
    graphics_context_set_fill_color(ctx, prv_dim(z));
    prv_fill_ring(ctx, gauge, 4, a0, seg_end);
    if (cur > a0) {
      graphics_context_set_fill_color(ctx, prv_neon(z));
      prv_fill_ring(ctx, gauge, 9, a0, cur < seg_end ? cur : seg_end);
    }
  }
  if (s_current_hr > 0) {
    int32_t a = DEG_TO_TRIGANGLE(cur);
    graphics_context_set_stroke_color(ctx, GColorWhite);
    graphics_context_set_stroke_width(ctx, 3);
    graphics_draw_line(ctx, prv_polar(c, a, 117), prv_polar(c, a, 129));
    graphics_context_set_fill_color(ctx, GColorWhite);
    graphics_fill_circle(ctx, prv_polar(c, a, 123), 4);
  }

  // 5) HUD corner brackets around the clock, and the tag at the top
  graphics_context_set_stroke_color(ctx, GColorMagenta);
  graphics_context_set_stroke_width(ctx, 2);
  const int bx0 = c.x - 68, bx1 = c.x + 68, by0 = 80, by1 = 124, bl = 9;
  graphics_draw_line(ctx, GPoint(bx0, by0), GPoint(bx0 + bl, by0));
  graphics_draw_line(ctx, GPoint(bx0, by0), GPoint(bx0, by0 + bl));
  graphics_draw_line(ctx, GPoint(bx1, by0), GPoint(bx1 - bl, by0));
  graphics_draw_line(ctx, GPoint(bx1, by0), GPoint(bx1, by0 + bl));
  graphics_draw_line(ctx, GPoint(bx0, by1), GPoint(bx0 + bl, by1));
  graphics_draw_line(ctx, GPoint(bx0, by1), GPoint(bx0, by1 - bl));
  graphics_draw_line(ctx, GPoint(bx1, by1), GPoint(bx1 - bl, by1));
  graphics_draw_line(ctx, GPoint(bx1, by1), GPoint(bx1, by1 - bl));

  graphics_context_set_text_color(ctx, GColorCyan);
  graphics_draw_text(ctx, "CYCLE//HR", s_font_label_12, GRect(c.x - 50, 38, 100, 14),
                     GTextOverflowModeFill, GTextAlignmentCenter, NULL);
}

// Once a second: a short glitch in the clock's shadow, and the "NO SIGNAL" blink
static GRect s_shadow_base;

static void prv_round_tick_effects(int sec) {
  if (s_time_shadow_layer) {
    int dx = -2, dy = 1;
    int phase = sec % 10;
    if (phase == 0) { dx = 5; dy = -1; }
    else if (phase == 1) { dx = -4; dy = 2; }
    GRect f = s_shadow_base;
    f.origin.x += dx;
    f.origin.y += dy;
    layer_set_frame(text_layer_get_layer(s_time_shadow_layer), f);
  }
  if (s_hr_label_layer && s_current_hr <= 0) {
    layer_set_hidden(text_layer_get_layer(s_hr_label_layer), s_blink);
  }
}
#endif

// --- events -------------------------------------------------------------------

static void prv_tick_handler(struct tm *tick_time, TimeUnits units_changed) {
  if (units_changed & SECOND_UNIT) {
    s_blink = !s_blink;
    if (s_heart_layer) layer_mark_dirty(s_heart_layer);
#if defined(PBL_ROUND)
    prv_round_tick_effects(tick_time->tm_sec);
#endif
  }
  if (units_changed & MINUTE_UNIT) {
    prv_update_time();
    s_current_hr = prv_read_current_hr();
    prv_update_hr_text();
    prv_record_sample();
  }
}

#if defined(PBL_HEALTH)
static void prv_health_handler(HealthEventType event, void *context) {
  // React to every health event: HealthEventHeartRateUpdate is only
  // delivered on newer firmware; movement/significant events also carry
  // updated HR data, so we always re-read to be safe.
  (void)event;
  s_current_hr = prv_read_current_hr();
  prv_update_hr_text();
}
#endif

static void prv_inbox_received(DictionaryIterator *iter, void *context) {
  Tuple *temp = dict_find(iter, MESSAGE_KEY_TEMPERATURE);
  Tuple *cond = dict_find(iter, MESSAGE_KEY_CONDITIONS);
  Tuple *icon = dict_find(iter, MESSAGE_KEY_ICON);
  Tuple *max_hr = dict_find(iter, MESSAGE_KEY_MAX_HR);
  Tuple *tfmt = dict_find(iter, MESSAGE_KEY_TIME_FORMAT);

  // Settings from the config screen
  if (max_hr || tfmt) {
    if (max_hr) {
      int v = (int)max_hr->value->int32;
      if (v >= 100 && v <= 230) s_max_hr = v;
    }
    if (tfmt) {
      int v = (int)tfmt->value->int32;
      if (v >= 0 && v <= TIME_FORMAT_24H) s_time_format = v;
    }
    prv_save_settings();
    prv_update_time();
    prv_update_hr_text();
    prv_refresh_graphs();
  }

  if (temp) {
    snprintf(s_temp_buf, sizeof(s_temp_buf), "%d°C", (int)temp->value->int32);
    text_layer_set_text(s_temp_layer, s_temp_buf);
  }
  if (cond) {
    snprintf(s_cond_buf, sizeof(s_cond_buf), "%s", cond->value->cstring);
    text_layer_set_text(s_cond_layer, s_cond_buf);
  }
  if (icon) {
    s_weather_icon = (int)icon->value->int32;
  }
  s_weather_valid = true;
  layer_mark_dirty(s_weather_icon_layer);
}

// --- window -------------------------------------------------------------------

static TextLayer *prv_make_text(Layer *parent, GRect frame, GFont font,
                                GTextAlignment align, const char *text) {
  TextLayer *tl = text_layer_create(frame);
  text_layer_set_background_color(tl, GColorClear);
  text_layer_set_text_color(tl, GColorWhite);
  text_layer_set_font(tl, font);
  text_layer_set_text_alignment(tl, align);
  if (text) text_layer_set_text(tl, text);
  layer_add_child(parent, text_layer_get_layer(tl));
  return tl;
}

#if defined(PBL_ROUND)
// Round layout. Everything inside the 94-pixel-radius face is placed by hand so that
// each text stays inside the circle (the rows near the top and bottom are narrower):
//   38 tag   60-78 weather   76-126 clock   126-144 date   146-190 HR   190-218 unit, zone
// The ring face (prv_ring_update_proc) draws the gauge, the 60 bars and the HUD.
static void prv_build_round(Layer *root, GRect bounds) {
  const int cx = bounds.size.w / 2;

  s_bg_layer = layer_create(bounds);
  layer_set_update_proc(s_bg_layer, prv_ring_update_proc);
  layer_add_child(root, s_bg_layer);

  // weather row
  s_weather_icon_layer = layer_create(GRect(cx - 58, 60, 18, 18));
  layer_set_update_proc(s_weather_icon_layer, prv_weather_icon_update_proc);
  layer_add_child(root, s_weather_icon_layer);
  s_temp_layer = prv_make_text(root, GRect(cx - 36, 58, 40, 20),
                               s_font_label_14, GTextAlignmentLeft, "--°C");
  s_cond_layer = prv_make_text(root, GRect(cx + 4, 58, 62, 20),
                               s_font_label_14, GTextAlignmentRight, "");
  text_layer_set_text_color(s_temp_layer, GColorCyan);
  text_layer_set_text_color(s_cond_layer, GColorCyan);

  // clock: a magenta shadow behind the cyan digits
  s_shadow_base = GRect(20, 76, bounds.size.w - 40, 50);
  s_time_shadow_layer = prv_make_text(root, s_shadow_base, s_font_time,
                                      GTextAlignmentCenter, "--:--");
  text_layer_set_text_color(s_time_shadow_layer, GColorMagenta);
  prv_round_tick_effects(2);  // puts the shadow at its resting offset
  s_time_layer = prv_make_text(root, s_shadow_base, s_font_time, GTextAlignmentCenter, "--:--");
  text_layer_set_text_color(s_time_layer, GColorCyan);

  // date and AM/PM
  s_date_layer = prv_make_text(root, GRect(cx - 62, 126, 124, 20),
                               s_font_label_18, GTextAlignmentCenter, "");
  s_ampm_layer = prv_make_text(root, GRect(cx + 38, 128, 36, 18),
                               s_font_label_14, GTextAlignmentLeft, "");
  text_layer_set_text_color(s_ampm_layer, GColorYellow);

  // heart rate: heart icon, number (coloured by zone), unit and zone name
  s_heart_layer = layer_create(GRect(cx - 74, 154, 30, 30));
  layer_set_update_proc(s_heart_layer, prv_heart_update_proc);
  layer_add_child(root, s_heart_layer);
  s_hr_value_layer = prv_make_text(root, GRect(cx - 44, 146, 88, 44),
                                   s_font_hr, GTextAlignmentCenter, "--");
  s_hr_unit_layer = prv_make_text(root, GRect(cx - 30, 188, 60, 16),
                                  s_font_label_14, GTextAlignmentCenter, "BPM");
  text_layer_set_text_color(s_hr_unit_layer, GColorCyan);
  s_zones_label_layer = prv_make_text(root, GRect(cx - 50, 203, 100, 16),
                                      s_font_label_14, GTextAlignmentCenter, "");

  // status line in the gap at the bottom of the gauge
  s_hr_label_layer = prv_make_text(root, GRect(cx - 55, 241, 110, 16),
                                   s_font_label_12, GTextAlignmentCenter, "");
}
#endif

static void prv_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(root);
  const int w = bounds.size.w;
  const int h = bounds.size.h;
  const bool big = h >= 200;  // emery (200x228) vs diorite (144x168)

#if !defined(PBL_ROUND)
  // Section heights — give the HR row more room so the number can be larger
  // emery: weather=29 time=61 hr=57 label=14 chart=53 legend=14  total=228
  // diorite: weather=21 time=45 hr=42 label=14 chart=32 legend=14  total=168
  const int weather_h = h * 13 / 100;
  const int time_h    = h * 27 / 100;
  const int hr_h      = h * 25 / 100;
  const int label_h   = 14;
  const int legend_h  = 14;
  const int chart_h   = h - weather_h - time_h - hr_h - label_h - legend_h;

  const int right_w   = w * 30 / 100;   // column for AM/PM + date
#endif

  // Load Orbitron custom fonts. Use larger sizes on emery, smaller on the
  // narrower diorite, so "HH:MM" and a 3-digit HR both fit their layers.
  if (big) {
    s_font_time = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_ORBITRON_40));
    s_font_hr   = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_ORBITRON_36));
  } else {
    s_font_time = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_ORBITRON_28));
    s_font_hr   = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_ORBITRON_24));
  }
  // Saira SemiCondensed for all labels. The narrow diorite (144px) uses a
  // smaller size across the board so nothing clips; emery (200px) is larger.
  s_font_label_12 = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_SAIRA_12));
  s_font_label_14 = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_SAIRA_14));
  s_font_label_18 = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_SAIRA_18));
  s_font_label_24 = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_SAIRA_24));
  s_font_label_sm = big ? s_font_label_14 : s_font_label_12;  // 14 emery / 12 diorite
#if !defined(PBL_ROUND)
  GFont label_sm  = s_font_label_sm;
  GFont label_mid = big ? s_font_label_18 : s_font_label_12;  // 18 emery / 12 diorite
  const int label_mid_h = big ? 20 : 14;
  GFont bpm_font = big ? s_font_label_24 : s_font_label_12;
  const int bpm_w = big ? 46 : 24;

  int y = 0;
  s_bg_layer = layer_create(bounds);
  layer_set_update_proc(s_bg_layer, prv_bg_update_proc);
  layer_add_child(root, s_bg_layer);

  // ── weather row ───────────────────────────────────────────────────────────
  const int icon_sz = weather_h - 2;
  s_weather_icon_layer = layer_create(GRect(2, y + 1, icon_sz, icon_sz));
  layer_set_update_proc(s_weather_icon_layer, prv_weather_icon_update_proc);
  layer_add_child(root, s_weather_icon_layer);
  const int wty = y + (weather_h - label_mid_h) / 2;
  s_temp_layer = prv_make_text(root, GRect(icon_sz + 4, wty, w * 37 / 100, label_mid_h + 2),
                               label_mid, GTextAlignmentLeft, "--°C");
  s_cond_layer = prv_make_text(root, GRect(w / 2, wty, w / 2 - 2, label_mid_h + 2),
                               label_mid, GTextAlignmentRight, "");
  y += weather_h;
  s_sep_y[0] = y;

  // ── time row — Orbitron digits ────────────────────────────────────────────
  // Widen the time layer past the right column's (empty) left padding so the
  // digits have enough room; the date is right-aligned and short.
  s_time_layer = prv_make_text(root, GRect(2, y + 4, w - right_w + 8, time_h),
                               s_font_time, GTextAlignmentLeft, "--:--");
  // Widen the info column on emery so long day names like "WED 12" don't clip.
  // Start from 55% of screen width (110px on emery) instead of 70% (142px).
  // The Orbitron time digits are left-aligned and never visually reach x=110.
  const int info_x = big ? (w * 55 / 100) : (w - right_w + 2);
  const int info_w = big ? (w - info_x - 2) : (right_w - 4);
  s_ampm_layer = prv_make_text(root, GRect(info_x, y + 4, info_w, label_mid_h),
                               label_mid, GTextAlignmentRight, "");
  s_date_layer = prv_make_text(root, GRect(info_x, y + 4 + label_mid_h + 2,
                               info_w, label_mid_h), label_mid, GTextAlignmentRight, "");
  y += time_h;
  s_sep_y[1] = y;

  // ── heart rate row ────────────────────────────────────────────────────────
  s_hr_label_layer = prv_make_text(root, GRect(4, y + 2, w / 2, 14),
                                   label_sm, GTextAlignmentLeft, "HEART RATE");
  const int heart_h = hr_h - 16;
  const int heart_w = heart_h + 8;
  const int heart_x = 6;  // aligned under the "HEART RATE" label
  s_heart_layer = layer_create(GRect(heart_x, y + 16, heart_w, heart_h));
  layer_set_update_proc(s_heart_layer, prv_heart_update_proc);
  layer_add_child(root, s_heart_layer);

  // "bpm" is pinned to the right edge (right-aligned). The HR number is
  // right-aligned ending just left of it, with room for 3 digits.
  const int hr_val_left = heart_x + heart_w + 2;
  s_hr_value_layer = prv_make_text(root,
    GRect(hr_val_left, y + 8, (w - bpm_w - 6) - hr_val_left, hr_h - 8),
    s_font_hr, GTextAlignmentRight, "--");
  // Align bpm bottom with HR number text bottom.
  // HR text bottom ≈ (y+8) + font_size (36 emery / 24 diorite).
  // bpm top = HR text bottom - bpm font_size (24 emery / 18 diorite).
  const int bpm_top = y + 8 + (big ? (36 - 24) : (24 - 12));
  s_hr_unit_layer = prv_make_text(root, GRect(w - bpm_w - 2, bpm_top, bpm_w, big ? 26 : 22),
                                  bpm_font, GTextAlignmentRight, "bpm");
  y += hr_h;
  s_sep_y[2] = y;

  // ── 1-MIN HR ZONES label ─────────────────────────────────────────────────
  s_zones_label_layer = prv_make_text(root, GRect(0, y + 1, w, label_h),
                                      label_sm, GTextAlignmentCenter, "1-MIN HR ZONES");
  y += label_h;

  // ── chart + legend ────────────────────────────────────────────────────────
  s_chart_layer = layer_create(GRect(2, y, w - 4, chart_h));
  layer_set_update_proc(s_chart_layer, prv_chart_update_proc);
  layer_add_child(root, s_chart_layer);
  y += chart_h;

  s_legend_layer = layer_create(GRect(2, y, w - 4, legend_h));
  layer_set_update_proc(s_legend_layer, prv_legend_update_proc);
  layer_add_child(root, s_legend_layer);

#else
  (void)w;
  prv_build_round(root, bounds);
#endif

  prv_update_time();
  s_current_hr = prv_read_current_hr();
  prv_update_hr_text();
}

static void prv_window_unload(Window *window) {
  fonts_unload_custom_font(s_font_time);
  fonts_unload_custom_font(s_font_hr);
  fonts_unload_custom_font(s_font_label_12);
  fonts_unload_custom_font(s_font_label_14);
  fonts_unload_custom_font(s_font_label_18);
  fonts_unload_custom_font(s_font_label_24);
  layer_destroy(s_bg_layer);
  layer_destroy(s_weather_icon_layer);
  text_layer_destroy(s_temp_layer);
  text_layer_destroy(s_cond_layer);
  if (s_time_shadow_layer) text_layer_destroy(s_time_shadow_layer);
  text_layer_destroy(s_time_layer);
  text_layer_destroy(s_ampm_layer);
  text_layer_destroy(s_date_layer);
  text_layer_destroy(s_hr_label_layer);
  layer_destroy(s_heart_layer);
  text_layer_destroy(s_hr_value_layer);
  text_layer_destroy(s_hr_unit_layer);
  text_layer_destroy(s_zones_label_layer);
  if (s_chart_layer) layer_destroy(s_chart_layer);
  if (s_legend_layer) layer_destroy(s_legend_layer);
}

static void prv_init(void) {
  prv_load_settings();
  prv_load_history();

  // Register health and tick services BEFORE pushing the window so that
  // the initial HR read in window_load already has a sensor request in flight.
  tick_timer_service_subscribe(MINUTE_UNIT | SECOND_UNIT, prv_tick_handler);

#if defined(PBL_HEALTH)
  health_service_events_subscribe(prv_health_handler, NULL);
  health_service_set_heart_rate_sample_period(HR_SAMPLE_PERIOD_SEC);
#endif

  s_window = window_create();
  window_set_background_color(s_window, GColorBlack);
  window_set_window_handlers(s_window, (WindowHandlers) {
    .load = prv_window_load,
    .unload = prv_window_unload,
  });
  window_stack_push(s_window, true);

  app_message_register_inbox_received(prv_inbox_received);
  app_message_open(128, 32);
}

static void prv_deinit(void) {
  prv_save_history();
#if defined(PBL_HEALTH)
  health_service_set_heart_rate_sample_period(0);
  health_service_events_unsubscribe();
#endif
  tick_timer_service_unsubscribe();
  window_destroy(s_window);
}

int main(void) {
  prv_init();
  app_event_loop();
  prv_deinit();
}
