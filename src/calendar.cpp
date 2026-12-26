// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// GNOME-style calendar (matches js/ui/calendar.js Calendar widget).

#include "quick-settings.h"
#include "host-utils.h"
#include "i18n.h"
#include "notifications.h"
#include "plugin-host.h"
#include "plugin-ui-gtk.h"
#include "shell-panel.h"
#include "st-engine.h"
#include "system-status.h"

#include <windows.h>
#include <shellapi.h>

#include <time.h>
#include <string.h>
#include <algorithm>
#include <ctime>
#include <string>
#include <vector>

// Convenience for the language check used throughout this file.
static bool
is_zh (void)
{
  return winome::is_zh ();
}

static int
lookup_cal_length (const char *parent_cls, const char *cls, const char *prop,
                   int fallback)
{
  winome::StEngine *e = winome::StEngine::get ();
  if (e == nullptr)
    return fallback;
  double v = 0.0;
  if (parent_cls != nullptr) {
    winome::StEngine::Node parent (*e, nullptr, "", parent_cls, "");
    winome::StEngine::Node node (*e, &parent, "", cls, "");
    if (node.lookup_length (prop, &v) && v > 0.0)
      return (int)(v + 0.5);
  } else {
    winome::StEngine::Node node (*e, nullptr, "", cls, "");
    if (node.lookup_length (prop, &v) && v > 0.0)
      return (int)(v + 0.5);
  }
  return fallback;
}

static int
cal_col_spacing (void)
{
  return lookup_cal_length (nullptr, "datemenu-calendar-column", "spacing", 6);
}

static int
cal_displays_spacing (void)
{
  return lookup_cal_length ("datemenu-calendar-column",
                            "datemenu-displays-box", "spacing", 6);
}

static int
cal_events_list_spacing (void)
{
  winome::StEngine *e = winome::StEngine::get ();
  if (e == nullptr)
    return 6;
  winome::StEngine::Node btn (*e, nullptr, "", "events-button", "");
  winome::StEngine::Node box (*e, &btn, "", "events-box", "");
  winome::StEngine::Node list (*e, &box, "", "events-list", "");
  double v = 0.0;
  if (list.lookup_length ("spacing", &v) && v > 0.0)
    return (int)(v + 0.5);
  return 6;
}

struct CalThemeMetrics {
  bool resolved = false;
  int controls_spacing = 6;
  int header_spacing = 6;
  int source_icon_size = 16;
  int box_spacing = 6;
  int content_spacing = 4;
  int media_icon_size = 32;
};

static const CalThemeMetrics &
cal_theme_metrics (void)
{
  static CalThemeMetrics m;
  if (!m.resolved) {
    m.resolved = true;
    m.controls_spacing = lookup_cal_length (nullptr, "message-list-controls", "spacing", 6);
    m.header_spacing = lookup_cal_length ("message", "message-header", "spacing", 6);
    m.box_spacing = lookup_cal_length ("message", "message-box", "spacing", 6);
    m.media_icon_size = lookup_cal_length ("media-message", "message-icon message-themed-icon",
                                           "icon-size", 32);
    if (winome::StEngine *e = winome::StEngine::get ()) {
      winome::StEngine::Node msg (*e, nullptr, "", "message", "");
      winome::StEngine::Node hdr (*e, &msg, "", "message-header", "");
      winome::StEngine::Node icon (*e, &hdr, "", "message-source-icon", "");
      double v = 0.0;
      if (icon.lookup_length ("icon-size", &v) && v > 0.0)
        m.source_icon_size = (int)(v + 0.5);

      winome::StEngine::Node box (*e, &msg, "", "message-box", "");
      winome::StEngine::Node content (*e, &box, "", "message-content", "");
      v = 0.0;
      if (content.lookup_length ("spacing", &v) && v > 0.0)
        m.content_spacing = (int)(v + 0.5);
    }
  }
  return m;
}

static int cal_msg_controls_spacing (void) { return cal_theme_metrics ().controls_spacing; }
static int cal_msg_header_spacing (void)   { return cal_theme_metrics ().header_spacing; }
static int cal_msg_source_icon_size (void) { return cal_theme_metrics ().source_icon_size; }
static int cal_msg_box_spacing (void)      { return cal_theme_metrics ().box_spacing; }
static int cal_msg_content_spacing (void)  { return cal_theme_metrics ().content_spacing; }
static int cal_media_icon_size (void)      { return cal_theme_metrics ().media_icon_size; }

// Calendar state.
typedef struct {
  int selected_year;
  int selected_month;   // 0..11
  int selected_day;
  int week_start;       // 0=Sunday..6=Saturday

  GtkWidget *root;
  GtkWidget *grid;
  GtkWidget *month_label;
  GtkWidget *today_btn;
  GtkWidget *day_header_label;
  GtkWidget *date_header_label;
  GtkWidget *events_title_label;
  GtkWidget *dnd_switch;
  GtkWidget *utc_time_label;
  GtkWidget *utc_offset_label;

  GtkWidget *message_scroll;
  GtkWidget *message_view;
  GtkWidget *placeholder;
  GtkWidget *clear_btn;
  GtkWidget *notif_header_slots_box;
  GtkWidget *sidebar_slots_box;
  GtkWidget *events_slots_box;
  uint64_t last_notif_gen;
  int64_t last_age_minute;
  bool messages_dirty;
} CalendarData;

static int
resolve_user_week_start_sun0 (void)
{
  DWORD win_first = 0;
  if (GetLocaleInfoEx (LOCALE_NAME_USER_DEFAULT,
                       LOCALE_IFIRSTDAYOFWEEK | LOCALE_RETURN_NUMBER,
                       reinterpret_cast<LPWSTR> (&win_first),
                       sizeof (win_first) / sizeof (wchar_t)) > 0) {
    // Win32 LOCALE_IFIRSTDAYOFWEEK uses 0=Monday..6=Sunday; convert to 0=Sunday..6=Saturday.
    return static_cast<int> ((win_first + 1) % 7);
  }
  return 0;
}

static void calendar_rebuild (CalendarData *data);

// Weekday abbreviation for a day index (0=Sunday). Matches
// _getCalendarDayAbbreviation in calendar.js.
static const char *
weekday_abbrev (int day)
{
  static const char *zh[] = {"日", "一", "二", "三", "四", "五", "六"};
  static const char *en[] = {"S", "M", "T", "W", "T", "F", "S"};
  return is_zh () ? zh[day] : en[day];
}

static const char *
month_name (int month)
{
  static const char *zh[] = {"一月", "二月", "三月", "四月", "五月", "六月",
                             "七月", "八月", "九月", "十月", "十一月", "十二月"};
  static const char *en[] = {"January", "February", "March", "April", "May",
                             "June", "July", "August", "September", "October",
                             "November", "December"};
  return is_zh () ? zh[month] : en[month];
}

static bool
is_selected_date_today (const CalendarData *data)
{
  if (data == nullptr)
    return true;
  GDateTime *now = g_date_time_new_now_local ();
  if (now == nullptr)
    return true;
  bool eq = (g_date_time_get_year (now) == data->selected_year &&
             g_date_time_get_month (now) == data->selected_month + 1 &&
             g_date_time_get_day_of_month (now) == data->selected_day);
  g_date_time_unref (now);
  return eq;
}

static void
update_today_button_reactive (CalendarData *data)
{
  if (data == nullptr || data->today_btn == nullptr)
    return;
  // Upstream dateMenu.js TodayButton: non-reactive when Today is already
  // selected so hovering does not flash an inactive button highlight.
  const bool on_today = is_selected_date_today (data);
  gtk_widget_set_can_target (data->today_btn, on_today ? FALSE : TRUE);
  if (on_today)
    gtk_widget_add_css_class (data->today_btn, "today-selected");
  else
    gtk_widget_remove_css_class (data->today_btn, "today-selected");
}

static void
update_events_heading (CalendarData *data)
{
  if (data == nullptr || data->events_title_label == nullptr)
    return;
  GDateTime *now = g_date_time_new_now_local ();
  GDateTime *sel = g_date_time_new_local (
      data->selected_year, data->selected_month + 1, data->selected_day,
      0, 0, 0.0);
  if (now == nullptr || sel == nullptr) {
    if (now != nullptr) g_date_time_unref (now);
    if (sel != nullptr) g_date_time_unref (sel);
    return;
  }
  GDateTime *today0 = g_date_time_new_local (
      g_date_time_get_year (now), g_date_time_get_month (now),
      g_date_time_get_day_of_month (now), 0, 0, 0.0);
  GTimeSpan diff_days =
      g_date_time_difference (sel, today0) / G_TIME_SPAN_DAY;
  gchar buf[64];
  if (diff_days == 0) {
    snprintf (buf, sizeof (buf), "%s", is_zh () ? "今天" : "Today");
  } else if (diff_days == -1) {
    snprintf (buf, sizeof (buf), "%s", is_zh () ? "昨天" : "Yesterday");
  } else if (diff_days == 1) {
    snprintf (buf, sizeof (buf), "%s", is_zh () ? "明天" : "Tomorrow");
  } else if (data->selected_year == g_date_time_get_year (now)) {
    if (is_zh ())
      snprintf (buf, sizeof (buf), "%d月%d日", data->selected_month + 1,
                data->selected_day);
    else
      snprintf (buf, sizeof (buf), "%s %d", month_name (data->selected_month),
                data->selected_day);
  } else {
    if (is_zh ())
      snprintf (buf, sizeof (buf), "%d年%d月%d日", data->selected_year,
                data->selected_month + 1, data->selected_day);
    else
      snprintf (buf, sizeof (buf), "%s %d, %d",
                month_name (data->selected_month), data->selected_day,
                data->selected_year);
  }
  gtk_label_set_text (GTK_LABEL (data->events_title_label), buf);
  g_date_time_unref (today0);
  g_date_time_unref (sel);
  g_date_time_unref (now);
}

static void
update_month_label (CalendarData *data)
{
  GDateTime *now = g_date_time_new_now_local ();
  int cur_year = now != nullptr ? g_date_time_get_year (now) : data->selected_year;
  if (now != nullptr)
    g_date_time_unref (now);

  // Upstream calendar.js: show only the month name in the current year;
  // include the year only when viewing a different year.
  gchar text[64];
  if (data->selected_year == cur_year) {
    snprintf (text, sizeof (text), "%s", month_name (data->selected_month));
  } else if (is_zh ()) {
    snprintf (text, sizeof (text), "%d年%s", data->selected_year,
              month_name (data->selected_month));
  } else {
    snprintf (text, sizeof (text), "%s %d", month_name (data->selected_month),
              data->selected_year);
  }
  gtk_label_set_text (GTK_LABEL (data->month_label), text);
}

static void
on_prev_month (GtkButton *b G_GNUC_UNUSED, gpointer user_data)
{
  CalendarData *data = static_cast<CalendarData *>(user_data);
  if (data->selected_month == 0) {
    data->selected_month = 11;
    data->selected_year--;
  } else {
    data->selected_month--;
  }
  data->selected_day = winome::clamp_day_for_month (
      data->selected_year, data->selected_month + 1, data->selected_day);
  update_month_label (data);
  calendar_rebuild (data);
}

static void
on_next_month (GtkButton *b G_GNUC_UNUSED, gpointer user_data)
{
  CalendarData *data = static_cast<CalendarData *>(user_data);
  if (data->selected_month == 11) {
    data->selected_month = 0;
    data->selected_year++;
  } else {
    data->selected_month++;
  }
  data->selected_day = winome::clamp_day_for_month (
      data->selected_year, data->selected_month + 1, data->selected_day);
  update_month_label (data);
  calendar_rebuild (data);
}

static gboolean
on_calendar_scroll (GtkEventControllerScroll *ctrl G_GNUC_UNUSED,
                    double dx,
                    double dy,
                    gpointer user_data)
{
  if (dx < 0.0 || dy < 0.0)
    on_prev_month (nullptr, user_data);
  else if (dx > 0.0 || dy > 0.0)
    on_next_month (nullptr, user_data);
  return TRUE;
}

static void
on_day_clicked (GtkButton *button, gpointer user_data)
{
  CalendarData *data = static_cast<CalendarData *>(user_data);
  int day = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (button), "day"));
  int month = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (button), "month"));
  int year = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (button), "year"));

  data->selected_day = day;
  data->selected_month = month - 1;  // GDateTime month is 1-based
  data->selected_year = year;
  update_month_label (data);
  calendar_rebuild (data);
}

static void
on_today_button_clicked (GtkButton *b G_GNUC_UNUSED, gpointer user_data)
{
  CalendarData *data = static_cast<CalendarData *>(user_data);
  GDateTime *now = g_date_time_new_now_local ();
  data->selected_year = g_date_time_get_year (now);
  data->selected_month = g_date_time_get_month (now) - 1;
  data->selected_day = g_date_time_get_day_of_month (now);
  g_date_time_unref (now);
  update_month_label (data);
  calendar_rebuild (data);
}

static void
on_events_or_clocks_clicked (GtkButton *b G_GNUC_UNUSED,
                             gpointer G_GNUC_UNUSED user_data)
{
  ShellExecuteW (nullptr, L"open", L"ms-clock:", nullptr, nullptr,
                 SW_SHOWNORMAL);
}

static gboolean
on_datemenu_dnd_state_set (GtkSwitch *sw G_GNUC_UNUSED,
                           gboolean state,
                           gpointer G_GNUC_UNUSED user_data)
{
  winome::set_do_not_disturb (state != FALSE);
  winome::notifications_notify_dnd_changed ();
  return FALSE;
}

static void
on_media_prev_clicked (GtkButton *b G_GNUC_UNUSED,
                       gpointer G_GNUC_UNUSED user_data)
{
  winome::notifications_media_action (winome::WinomeMediaAction::Previous);
}

static void
on_media_play_pause_clicked (GtkButton *b G_GNUC_UNUSED,
                             gpointer G_GNUC_UNUSED user_data)
{
  winome::notifications_media_action (winome::WinomeMediaAction::PlayPause);
}

static void
on_media_next_clicked (GtkButton *b G_GNUC_UNUSED,
                       gpointer G_GNUC_UNUSED user_data)
{
  winome::notifications_media_action (winome::WinomeMediaAction::Next);
}

static void
schedule_calendar_popover_sync (GtkWidget *widget)
{
  if (widget == nullptr)
    return;
  g_object_ref (widget);
  g_idle_add_full (
      G_PRIORITY_DEFAULT_IDLE,
      +[] (gpointer ud) -> gboolean {
        GtkWidget *w = GTK_WIDGET (ud);
        if (w != nullptr && gtk_widget_get_mapped (w)) {
          winome_shell_panel_sync_popover_size (w);
          gtk_widget_queue_draw (w);
        }
        return G_SOURCE_REMOVE;
      },
      widget, g_object_unref);
}

static void
on_notif_close_clicked (GtkButton *btn, gpointer G_GNUC_UNUSED user_data)
{
  uint64_t *key = static_cast<uint64_t *> (
      g_object_get_data (G_OBJECT (btn), "notif-key"));
  if (key == nullptr || *key == 0)
    return;
  const uint64_t k = *key;
  // Defer dismissal out of GtkButton::clicked so rebuilding the message list
  // never destroys @btn while its click signal is still dispatching.
  g_idle_add_full (
      G_PRIORITY_DEFAULT_IDLE,
      +[] (gpointer ud) -> gboolean {
        auto *kp = static_cast<uint64_t *> (ud);
        if (kp != nullptr)
          winome::notifications_dismiss (*kp);
        return G_SOURCE_REMOVE;
      },
      new uint64_t (k),
      +[] (gpointer p) { delete static_cast<uint64_t *> (p); });
}

static void
on_clear_notifs_clicked (GtkButton *b G_GNUC_UNUSED,
                         gpointer G_GNUC_UNUSED user_data)
{
  winome::notifications_clear_all ();
}

static void
free_notif_key (gpointer data)
{
  delete static_cast<uint64_t *> (data);
}

static GtkWidget *
create_media_card (const winome::WinomeMediaInfo &media)
{
  GtkWidget *card = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_add_css_class (card, "message");
  gtk_widget_add_css_class (card, "media-message");

  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, cal_msg_box_spacing ());
  gtk_widget_add_css_class (row, "message-box");

  GtkWidget *art = gtk_image_new_from_icon_name ("audio-x-generic-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (art), cal_media_icon_size ());
  gtk_widget_add_css_class (art, "message-icon");
  gtk_widget_add_css_class (art, "message-themed-icon");
  gtk_box_append (GTK_BOX (row), art);

  GtkWidget *info = gtk_box_new (GTK_ORIENTATION_VERTICAL, cal_msg_content_spacing ());
  gtk_widget_add_css_class (info, "message-content");
  gtk_widget_set_hexpand (info, TRUE);
  gtk_widget_set_valign (info, GTK_ALIGN_CENTER);

  const char *title_text = media.title.empty ()
      ? (is_zh () ? "正在播放媒体" : "Media Playback")
      : media.title.c_str ();
  GtkWidget *title = gtk_label_new (title_text);
  gtk_widget_add_css_class (title, "message-title");
  gtk_label_set_xalign (GTK_LABEL (title), 0.0f);
  gtk_label_set_ellipsize (GTK_LABEL (title), PANGO_ELLIPSIZE_END);
  gtk_box_append (GTK_BOX (info), title);

  std::string sub = media.artist;
  if (!media.album.empty ()) {
    if (!sub.empty ())
      sub += " — ";
    sub += media.album;
  }
  if (!sub.empty ()) {
    GtkWidget *artist = gtk_label_new (sub.c_str ());
    gtk_label_set_xalign (GTK_LABEL (artist), 0.0f);
    gtk_label_set_ellipsize (GTK_LABEL (artist), PANGO_ELLIPSIZE_END);
    gtk_box_append (GTK_BOX (info), artist);
  }
  gtk_box_append (GTK_BOX (row), info);

  GtkWidget *btns = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_widget_set_valign (btns, GTK_ALIGN_CENTER);

  GtkWidget *prev = gtk_button_new_from_icon_name ("media-skip-backward-symbolic");
  gtk_widget_add_css_class (prev, "message-media-control");
  gtk_widget_set_focus_on_click (prev, FALSE);
  g_signal_connect (prev, "clicked", G_CALLBACK (on_media_prev_clicked), nullptr);
  gtk_box_append (GTK_BOX (btns), prev);

  GtkWidget *play = gtk_button_new_from_icon_name (
      media.playing ? "media-playback-pause-symbolic"
                    : "media-playback-start-symbolic");
  gtk_widget_add_css_class (play, "message-media-control");
  gtk_widget_set_focus_on_click (play, FALSE);
  g_signal_connect (play, "clicked",
                    G_CALLBACK (on_media_play_pause_clicked), nullptr);
  gtk_box_append (GTK_BOX (btns), play);

  GtkWidget *next = gtk_button_new_from_icon_name ("media-skip-forward-symbolic");
  gtk_widget_add_css_class (next, "message-media-control");
  gtk_widget_set_focus_on_click (next, FALSE);
  g_signal_connect (next, "clicked", G_CALLBACK (on_media_next_clicked), nullptr);
  gtk_box_append (GTK_BOX (btns), next);

  gtk_box_append (GTK_BOX (row), btns);
  gtk_box_append (GTK_BOX (card), row);
  return card;
}

static GtkWidget *
create_icon_button (const char *icon_name,
                    int pixel_size,
                    const char *cls1,
                    const char *cls2,
                    const char *cls3 = nullptr,
                    const char *cls4 = nullptr)
{
  GtkWidget *btn = gtk_button_new ();
  GtkWidget *img = gtk_image_new_from_icon_name (icon_name);
  if (pixel_size > 0)
    gtk_image_set_pixel_size (GTK_IMAGE (img), pixel_size);
  gtk_button_set_child (GTK_BUTTON (btn), img);
  const char *classes[4] = {cls1, cls2, cls3, cls4};
  for (const char *cls : classes) {
    if (cls != nullptr && cls[0] != '\0')
      gtk_widget_add_css_class (btn, cls);
  }
  gtk_widget_set_halign (btn, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (btn, GTK_ALIGN_CENTER);
  gtk_widget_set_focus_on_click (btn, FALSE);
  return btn;
}

static void
on_notif_expand_clicked (GtkButton *btn, gpointer G_GNUC_UNUSED user_data)
{
  GtkLabel *body = GTK_LABEL (g_object_get_data (G_OBJECT (btn), "body-label"));
  if (body == nullptr)
    return;
  const bool collapsed = gtk_label_get_lines (body) >= 0;
  gtk_label_set_lines (body, collapsed ? -1 : 3);
  gtk_label_set_ellipsize (body, collapsed ? PANGO_ELLIPSIZE_NONE
                                          : PANGO_ELLIPSIZE_END);
  if (collapsed)
    gtk_widget_add_css_class (GTK_WIDGET (btn), "expanded");
  else
    gtk_widget_remove_css_class (GTK_WIDGET (btn), "expanded");
  schedule_calendar_popover_sync (GTK_WIDGET (btn));
}

static void
on_notif_card_clicked (GtkGestureClick *gesture,
                       int n_press G_GNUC_UNUSED,
                       double x,
                       double y,
                       gpointer user_data)
{
  GtkWidget *card = GTK_WIDGET (user_data);
  if (card != nullptr) {
    GtkWidget *picked = gtk_widget_pick (card, x, y, GTK_PICK_DEFAULT);
    for (GtkWidget *w = picked; w != nullptr && w != card;
         w = gtk_widget_get_parent (w)) {
      if (GTK_IS_BUTTON (w))
        return;
    }
  }
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  auto *key = static_cast<uint64_t *> (
      g_object_get_data (G_OBJECT (card), "notif-key"));
  if (key != nullptr && *key != 0) {
    winome::notifications_activate (*key, -1);
    winome_shell_panel_close_popovers ();
  }
}

struct NotifActionData {
  uint64_t key = 0;
  int action_index = -1;
};

static void
free_notif_action_data (gpointer data)
{
  delete static_cast<NotifActionData *> (data);
}

static void
on_notif_action_clicked (GtkButton *btn, gpointer G_GNUC_UNUSED user_data)
{
  auto *act = static_cast<NotifActionData *> (
      g_object_get_data (G_OBJECT (btn), "notif-action"));
  if (act != nullptr && act->key != 0) {
    winome::notifications_activate (act->key, act->action_index);
    winome_shell_panel_close_popovers ();
  }
}

#include <set>
#include <unordered_map>

static std::set<std::string> g_expanded_notif_groups;

static GdkTexture *
load_safe_cal_notif_texture (const std::string &path_utf8)
{
  if (path_utf8.empty ())
    return nullptr;
  WIN32_FILE_ATTRIBUTE_DATA fad {};
  const int wn = MultiByteToWideChar (CP_UTF8, 0, path_utf8.c_str (),
                                      static_cast<int> (path_utf8.size ()),
                                      nullptr, 0);
  if (wn <= 0)
    return nullptr;
  std::wstring wpath (static_cast<size_t> (wn), L'\0');
  MultiByteToWideChar (CP_UTF8, 0, path_utf8.c_str (),
                       static_cast<int> (path_utf8.size ()), &wpath[0], wn);
  if (!GetFileAttributesExW (wpath.c_str (), GetFileExInfoStandard, &fad) ||
      (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    return nullptr;
  const uint64_t fsize = (static_cast<uint64_t> (fad.nFileSizeHigh) << 32) |
                         static_cast<uint64_t> (fad.nFileSizeLow);
  if (fsize == 0 || fsize > 4u * 1024u * 1024u)
    return nullptr;
  GError *err = nullptr;
  GdkTexture *tex = gdk_texture_new_from_filename (path_utf8.c_str (), &err);
  if (err != nullptr)
    g_error_free (err);
  return tex;
}

struct NotifReplyData {
  uint64_t key = 0;
  int action_index = -1;
  std::string input_id;
  GtkWidget *entry = nullptr;
};

static void
on_notif_reply_submit (GtkWidget * /*w*/, gpointer ud)
{
  auto *d = static_cast<NotifReplyData *> (ud);
  if (d == nullptr || d->entry == nullptr)
    return;
  const char *txt = gtk_editable_get_text (GTK_EDITABLE (d->entry));
  if (txt == nullptr || txt[0] == '\0')
    return;
  winome::notifications_activate_with_input (d->key, d->action_index,
                                             d->input_id, txt);
}

static GtkWidget *
create_notification_card (const winome::ShellNotification &notif,
                          int64_t now_unix)
{
  GtkWidget *card = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_add_css_class (card, "message");
  g_object_set_data_full (G_OBJECT (card), "notif-key",
                          new uint64_t (notif.key), free_notif_key);

  const bool activatable = notif.from_winrt || !notif.app_id.empty () ||
                           !notif.launch_args.empty () || !notif.url.empty ();
  if (activatable) {
    GtkGesture *click = gtk_gesture_click_new ();
    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click),
                                   GDK_BUTTON_PRIMARY);
    g_signal_connect (click, "released", G_CALLBACK (on_notif_card_clicked),
                      card);
    gtk_widget_add_controller (card, GTK_EVENT_CONTROLLER (click));
    gtk_widget_set_cursor_from_name (card, "pointer");
  }

  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, cal_msg_header_spacing ());
  gtk_widget_add_css_class (header, "message-header");

  GtkWidget *src_icon = gtk_image_new_from_icon_name ("dialog-information-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (src_icon), cal_msg_source_icon_size ());
  gtk_widget_add_css_class (src_icon, "message-source-icon");
  gtk_box_append (GTK_BOX (header), src_icon);

  GtkWidget *hc = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_add_css_class (hc, "message-header-content");
  gtk_widget_set_hexpand (hc, TRUE);

  GtkWidget *app_lbl = gtk_label_new (
      notif.app_name.empty () ? "Windows" : notif.app_name.c_str ());
  gtk_widget_add_css_class (app_lbl, "message-source-title");
  gtk_label_set_xalign (GTK_LABEL (app_lbl), 0.0f);
  gtk_label_set_ellipsize (GTK_LABEL (app_lbl), PANGO_ELLIPSIZE_END);
  gtk_box_append (GTK_BOX (hc), app_lbl);

  std::string age = winome::format_notification_age (
      notif.timestamp_unix, now_unix, is_zh ());
  GtkWidget *time_lbl = gtk_label_new (age.c_str ());
  gtk_widget_add_css_class (time_lbl, "event-time");
  gtk_box_append (GTK_BOX (hc), time_lbl);
  gtk_box_append (GTK_BOX (header), hc);

  GtkWidget *body = nullptr;
  if (!notif.body.empty ()) {
    body = gtk_label_new (notif.body.c_str ());
    gtk_widget_add_css_class (body, "message-body");
    gtk_label_set_xalign (GTK_LABEL (body), 0.0f);
    gtk_label_set_wrap (GTK_LABEL (body), TRUE);
    gtk_label_set_wrap_mode (GTK_LABEL (body), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_lines (GTK_LABEL (body), 3);
    gtk_label_set_ellipsize (GTK_LABEL (body), PANGO_ELLIPSIZE_END);
  }

  const bool needs_expand =
      body != nullptr &&
      (g_utf8_strlen (notif.body.c_str (), -1) > 70 ||
       notif.body.size () > 110 ||
       notif.body.find ('\n') != std::string::npos);
  if (needs_expand) {
    GtkWidget *expand_btn = create_icon_button (
        "notification-expand-symbolic", 16,
        "message-expand-button", "icon-button");
    g_object_set_data (G_OBJECT (expand_btn), "body-label", body);
    g_signal_connect (expand_btn, "clicked",
                      G_CALLBACK (on_notif_expand_clicked), nullptr);
    gtk_box_append (GTK_BOX (header), expand_btn);
  }

  GtkWidget *close_btn = create_icon_button (
      "window-close-symbolic", 16,
      "message-close-button", "icon-button");
  g_object_set_data_full (G_OBJECT (close_btn), "notif-key",
                          new uint64_t (notif.key), free_notif_key);
  g_signal_connect (close_btn, "clicked",
                    G_CALLBACK (on_notif_close_clicked), nullptr);
  gtk_box_append (GTK_BOX (header), close_btn);
  gtk_box_append (GTK_BOX (card), header);

  GtkWidget *body_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, cal_msg_box_spacing ());
  gtk_widget_add_css_class (body_row, "message-box");

  if (!notif.image_logo_path.empty ()) {
    if (GdkTexture *logo_tex = load_safe_cal_notif_texture (notif.image_logo_path)) {
      GtkWidget *logo_pic = gtk_picture_new_for_paintable (GDK_PAINTABLE (logo_tex));
      g_object_unref (logo_tex);
      gtk_picture_set_content_fit (GTK_PICTURE (logo_pic), GTK_CONTENT_FIT_COVER);
      gtk_widget_set_size_request (logo_pic, 36, 36);
      gtk_widget_set_valign (logo_pic, GTK_ALIGN_START);
      gtk_box_append (GTK_BOX (body_row), logo_pic);
    }
  }

  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_VERTICAL, cal_msg_content_spacing ());
  gtk_widget_add_css_class (content, "message-content");
  gtk_widget_set_hexpand (content, TRUE);

  if (!notif.title.empty ()) {
    GtkWidget *title = gtk_label_new (notif.title.c_str ());
    gtk_widget_add_css_class (title, "message-title");
    gtk_label_set_xalign (GTK_LABEL (title), 0.0f);
    gtk_label_set_wrap (GTK_LABEL (title), TRUE);
    gtk_label_set_wrap_mode (GTK_LABEL (title), PANGO_WRAP_WORD_CHAR);
    gtk_box_append (GTK_BOX (content), title);
  }
  if (body != nullptr)
    gtk_box_append (GTK_BOX (content), body);

  if (!notif.image_hero_path.empty ()) {
    if (GdkTexture *hero_tex = load_safe_cal_notif_texture (notif.image_hero_path)) {
      GtkWidget *hero_pic = gtk_picture_new_for_paintable (GDK_PAINTABLE (hero_tex));
      g_object_unref (hero_tex);
      gtk_picture_set_content_fit (GTK_PICTURE (hero_pic), GTK_CONTENT_FIT_CONTAIN);
      gtk_widget_set_size_request (hero_pic, -1, 120);
      gtk_box_append (GTK_BOX (content), hero_pic);
    }
  }

  if (!notif.input_id.empty ()) {
    GtkWidget *reply_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *entry = gtk_entry_new ();
    gtk_widget_set_hexpand (entry, TRUE);
    gtk_entry_set_placeholder_text (
        GTK_ENTRY (entry),
        notif.input_placeholder.empty ()
            ? winome::tr ("Reply…", "回复…")
            : notif.input_placeholder.c_str ());
    GtkWidget *send_btn = gtk_button_new_with_label (winome::tr ("Send", "发送"));
    gtk_widget_add_css_class (send_btn, "notification-button");
    int reply_act_idx = notif.actions.empty () ? -1 : 0;
    auto *rd = new NotifReplyData {notif.key, reply_act_idx, notif.input_id, entry};
    g_object_set_data_full (
        G_OBJECT (reply_row), "reply-data", rd,
        [] (gpointer p) { delete static_cast<NotifReplyData *> (p); });
    g_signal_connect (entry, "activate", G_CALLBACK (on_notif_reply_submit), rd);
    g_signal_connect (send_btn, "clicked", G_CALLBACK (on_notif_reply_submit), rd);
    gtk_box_append (GTK_BOX (reply_row), entry);
    gtk_box_append (GTK_BOX (reply_row), send_btn);
    gtk_box_append (GTK_BOX (content), reply_row);
  }

  if (!notif.actions.empty ()) {
    GtkWidget *actions_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class (actions_box, "notification-actions");
    for (size_t i = 0; i < notif.actions.size (); ++i) {
      GtkWidget *btn =
          gtk_button_new_with_label (notif.actions[i].label.c_str ());
      gtk_widget_add_css_class (btn, "notification-button");
      gtk_widget_set_hexpand (btn, TRUE);
      gtk_widget_set_focus_on_click (btn, FALSE);
      g_object_set_data_full (
          G_OBJECT (btn), "notif-action",
          new NotifActionData {notif.key, static_cast<int> (i)},
          free_notif_action_data);
      g_signal_connect (btn, "clicked", G_CALLBACK (on_notif_action_clicked),
                        nullptr);
      gtk_box_append (GTK_BOX (actions_box), btn);
    }
    gtk_box_append (GTK_BOX (content), actions_box);
  }

  gtk_box_append (GTK_BOX (body_row), content);
  gtk_box_append (GTK_BOX (card), body_row);
  return card;
}

static void
set_cal_label_if_changed (GtkWidget *label, const char *text)
{
  if (label == nullptr || text == nullptr)
    return;
  if (g_strcmp0 (gtk_label_get_text (GTK_LABEL (label)), text) != 0)
    gtk_label_set_text (GTK_LABEL (label), text);
}

static void
rebuild_message_list (CalendarData *data, bool force = false)
{
  if (data == nullptr || data->message_view == nullptr)
    return;

  const uint64_t gen = winome::notifications_generation ();
  const int64_t now_unix = static_cast<int64_t> (std::time (nullptr));
  const int64_t now_minute = now_unix / 60;
  if (!force && !data->messages_dirty && data->last_notif_gen == gen &&
      data->last_age_minute == now_minute) {
    return;
  }
  data->last_notif_gen = gen;
  data->last_age_minute = now_minute;
  data->messages_dirty = false;

  while (GtkWidget *child = gtk_widget_get_first_child (data->message_view))
    gtk_box_remove (GTK_BOX (data->message_view), child);

  const winome::WinomeMediaInfo media = winome::notifications_get_media ();
  const auto notifs = winome::notifications_get_all ();

  if (media.active)
    gtk_box_append (GTK_BOX (data->message_view), create_media_card (media));

  // Group notifications by application (preserving newest-first group order).
  struct AppNotifGroup {
    std::string group_key;
    std::string display_name;
    std::vector<const winome::ShellNotification *> items;
  };
  std::vector<AppNotifGroup> groups;
  std::unordered_map<std::string, size_t> group_idx;
  for (const auto &notif : notifs) {
    const std::string gkey =
        !notif.app_id.empty () ? notif.app_id : notif.app_name;
    auto it = group_idx.find (gkey);
    if (it == group_idx.end ()) {
      group_idx[gkey] = groups.size ();
      groups.push_back (AppNotifGroup {
          gkey,
          notif.app_name.empty () ? "Windows" : notif.app_name,
          {&notif}});
    } else {
      groups[it->second].items.push_back (&notif);
    }
  }

  struct GroupToggleCtx {
    GtkWidget *root;
    std::string group_key;
  };
  auto connect_group_toggle = [&] (GtkWidget *btn, const std::string &gkey) {
    auto *tctx = new GroupToggleCtx {data->root, gkey};
    if (tctx->root != nullptr)
      g_object_ref (tctx->root);
    g_signal_connect_data (
        btn, "clicked",
        G_CALLBACK (+[] (GtkButton * /*b*/, gpointer ud) {
          auto *c = static_cast<GroupToggleCtx *> (ud);
          if (c == nullptr || c->root == nullptr)
            return;
          if (g_expanded_notif_groups.count (c->group_key) > 0)
            g_expanded_notif_groups.erase (c->group_key);
          else
            g_expanded_notif_groups.insert (c->group_key);
          // Defer rebuild out of GtkButton::clicked so @b is never destroyed
          // mid-signal.
          GtkWidget *cal = c->root;
          g_object_ref (cal);
          g_idle_add_full (
              G_PRIORITY_DEFAULT_IDLE,
              +[] (gpointer p) -> gboolean {
                GtkWidget *w = GTK_WIDGET (p);
                CalendarData *d = static_cast<CalendarData *> (
                    g_object_get_data (G_OBJECT (w), "calendar-data"));
                if (d != nullptr)
                  rebuild_message_list (d, true);
                return G_SOURCE_REMOVE;
              },
              cal, g_object_unref);
        }),
        tctx,
        [] (gpointer p, GClosure *) {
          auto *c = static_cast<GroupToggleCtx *> (p);
          if (c != nullptr) {
            if (c->root != nullptr)
              g_object_unref (c->root);
            delete c;
          }
        },
        static_cast<GConnectFlags> (0));
  };

  for (const auto &grp : groups) {
    if (grp.items.size () <= 1) {
      gtk_box_append (GTK_BOX (data->message_view),
                      create_notification_card (*grp.items[0], now_unix));
      continue;
    }

    const bool expanded = g_expanded_notif_groups.count (grp.group_key) > 0;
    GtkWidget *group_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_add_css_class (group_box, "message-notification-group");

    GtkWidget *hdr = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class (hdr, "message-group-header");

    GtkWidget *toggle_btn = gtk_button_new ();
    gtk_widget_add_css_class (toggle_btn, "message-group-toggle");
    gtk_widget_set_hexpand (toggle_btn, TRUE);
    gtk_widget_set_halign (toggle_btn, GTK_ALIGN_FILL);
    gtk_widget_set_focus_on_click (toggle_btn, FALSE);

    GtkWidget *toggle_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *chev = gtk_image_new_from_icon_name (
        expanded ? "pan-down-symbolic" : "pan-end-symbolic");
    gtk_image_set_pixel_size (GTK_IMAGE (chev), 14);
    gtk_widget_add_css_class (chev, "message-group-chevron");
    gtk_box_append (GTK_BOX (toggle_row), chev);

    GtkWidget *title_lbl = gtk_label_new (grp.display_name.c_str ());
    gtk_widget_add_css_class (title_lbl, "message-group-title");
    gtk_label_set_xalign (GTK_LABEL (title_lbl), 0.0f);
    gtk_label_set_ellipsize (GTK_LABEL (title_lbl), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars (GTK_LABEL (title_lbl), 24);
    gtk_widget_set_hexpand (title_lbl, TRUE);
    gtk_box_append (GTK_BOX (toggle_row), title_lbl);

    char count_buf[32];
    std::snprintf (count_buf, sizeof (count_buf), "%zu", grp.items.size ());
    GtkWidget *count_lbl = gtk_label_new (count_buf);
    gtk_widget_add_css_class (count_lbl, "message-group-count");
    gtk_widget_set_valign (count_lbl, GTK_ALIGN_CENTER);
    gtk_box_append (GTK_BOX (toggle_row), count_lbl);

    gtk_button_set_child (GTK_BUTTON (toggle_btn), toggle_row);
    connect_group_toggle (toggle_btn, grp.group_key);
    gtk_box_append (GTK_BOX (hdr), toggle_btn);

    GtkWidget *clear_grp_btn = gtk_button_new_with_label (winome::tr ("Clear", "清除"));
    gtk_widget_add_css_class (clear_grp_btn, "message-group-clear");
    gtk_widget_set_valign (clear_grp_btn, GTK_ALIGN_CENTER);
    gtk_widget_set_focus_on_click (clear_grp_btn, FALSE);
    auto *gkey_copy = new std::string (grp.group_key);
    g_signal_connect_data (
        clear_grp_btn, "clicked",
        G_CALLBACK (+[] (GtkButton * /*b*/, gpointer ud) {
          auto *k = static_cast<std::string *> (ud);
          if (k == nullptr || k->empty ())
            return;
          auto *owned = new std::string (*k);
          g_idle_add_full (
              G_PRIORITY_DEFAULT_IDLE,
              +[] (gpointer p) -> gboolean {
                auto *s = static_cast<std::string *> (p);
                if (s != nullptr)
                  winome::notifications_dismiss_group (*s);
                return G_SOURCE_REMOVE;
              },
              owned,
              +[] (gpointer p) { delete static_cast<std::string *> (p); });
        }),
        gkey_copy,
        [] (gpointer p, GClosure *) { delete static_cast<std::string *> (p); },
        static_cast<GConnectFlags> (0));
    gtk_box_append (GTK_BOX (hdr), clear_grp_btn);
    gtk_box_append (GTK_BOX (group_box), hdr);

    if (expanded) {
      for (size_t i = 0; i < grp.items.size (); ++i) {
        gtk_box_append (GTK_BOX (group_box),
                        create_notification_card (*grp.items[i], now_unix));
      }
    } else {
      GtkWidget *stack_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
      GtkWidget *top_card = create_notification_card (*grp.items[0], now_unix);
      gtk_widget_add_css_class (top_card, "message-stack-top");
      gtk_box_append (GTK_BOX (stack_box), top_card);

      const size_t hidden_count = grp.items.size () - 1;
      char peek_buf[96];
      if (is_zh ()) {
        std::snprintf (peek_buf, sizeof (peek_buf), "还有 %zu 条堆叠通知",
                       hidden_count);
      } else {
        std::snprintf (peek_buf, sizeof (peek_buf),
                       hidden_count == 1 ? "+1 more notification"
                                         : "+%zu more notifications",
                       hidden_count);
      }
      GtkWidget *peek_btn = gtk_button_new ();
      gtk_widget_add_css_class (peek_btn, "message-stack-peek");
      gtk_widget_set_hexpand (peek_btn, TRUE);
      gtk_widget_set_halign (peek_btn, GTK_ALIGN_FILL);
      gtk_widget_set_focus_on_click (peek_btn, FALSE);

      GtkWidget *peek_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
      gtk_widget_set_halign (peek_row, GTK_ALIGN_CENTER);
      GtkWidget *peek_icon = gtk_image_new_from_icon_name ("pan-down-symbolic");
      gtk_image_set_pixel_size (GTK_IMAGE (peek_icon), 12);
      GtkWidget *peek_lbl = gtk_label_new (peek_buf);
      gtk_box_append (GTK_BOX (peek_row), peek_icon);
      gtk_box_append (GTK_BOX (peek_row), peek_lbl);
      gtk_button_set_child (GTK_BUTTON (peek_btn), peek_row);
      connect_group_toggle (peek_btn, grp.group_key);
      gtk_box_append (GTK_BOX (stack_box), peek_btn);
      gtk_box_append (GTK_BOX (group_box), stack_box);
    }

    gtk_box_append (GTK_BOX (data->message_view), group_box);
  }

  const bool has_content = media.active || !notifs.empty ();
  if (data->message_scroll != nullptr)
    gtk_widget_set_visible (data->message_scroll, has_content ? TRUE : FALSE);
  if (data->placeholder != nullptr)
    gtk_widget_set_visible (data->placeholder, has_content ? FALSE : TRUE);
  if (data->clear_btn != nullptr) {
    // Upstream GNOME message-list-controls: keep Clear button visible and
    // insensitive when there are no notifications so controls stay balanced.
    gtk_widget_set_visible (data->clear_btn, TRUE);
    gtk_widget_set_sensitive (data->clear_btn, !notifs.empty () ? TRUE : FALSE);
  }

  gtk_widget_queue_resize (data->message_view);
  if (data->root != nullptr && gtk_widget_get_mapped (data->root))
    schedule_calendar_popover_sync (data->root);
}

static void
on_calendar_notifications_changed (void *user_data)
{
  GtkWidget *cal = GTK_WIDGET (user_data);
  if (cal == nullptr)
    return;
  CalendarData *data = static_cast<CalendarData *> (
      g_object_get_data (G_OBJECT (cal), "calendar-data"));
  if (data == nullptr)
    return;
  if (!gtk_widget_get_mapped (cal)) {
    data->messages_dirty = true;
    return;
  }
  if (data->dnd_switch != nullptr) {
    bool dnd_on = false;
    if (winome::get_do_not_disturb (&dnd_on)) {
      gboolean want = dnd_on ? TRUE : FALSE;
      if (gtk_switch_get_active (GTK_SWITCH (data->dnd_switch)) != want) {
        g_signal_handlers_block_by_func (data->dnd_switch,
            (gpointer) on_datemenu_dnd_state_set, NULL);
        gtk_switch_set_active (GTK_SWITCH (data->dnd_switch), want);
        gtk_switch_set_state (GTK_SWITCH (data->dnd_switch), want);
        g_signal_handlers_unblock_by_func (data->dnd_switch,
            (gpointer) on_datemenu_dnd_state_set, NULL);
      }
    }
  }
  winome::notifications_request_sync_async ();
  rebuild_message_list (data, false);
}

static std::vector<GtkWidget *> g_calendar_instances;

static void
sync_calendar_declarative_slots (
    CalendarData *data,
    const std::vector<winome::PluginUiSlotSpec> &all_slots)
{
  if (data == nullptr)
    return;
  auto emit_cb = [] (const std::string &pid, const std::string &slot,
                     const std::string &wid, const std::string &ev,
                     const std::string &val_json) {
    winome::plugin_host_emit_ui_event (pid, slot, wid, ev, val_json);
  };
  winome::rebuild_plugin_slot_box_gtk (
      data->notif_header_slots_box, "calendar.notifications_header", all_slots,
      winome::PluginUiSurface::PopoverCard, emit_cb);
  winome::rebuild_plugin_slot_box_gtk (
      data->sidebar_slots_box, "calendar.sidebar", all_slots,
      winome::PluginUiSurface::PopoverCard, emit_cb);
  winome::rebuild_plugin_slot_box_gtk (
      data->events_slots_box, "calendar.events", all_slots,
      winome::PluginUiSurface::PopoverCard, emit_cb);
}

static void
on_calendar_destroy (GtkWidget *cal, gpointer G_GNUC_UNUSED user_data)
{
  winome::notifications_remove_listener (on_calendar_notifications_changed, cal);
  g_calendar_instances.erase (
      std::remove (g_calendar_instances.begin (), g_calendar_instances.end (),
                   cal),
      g_calendar_instances.end ());
}

static void
calendar_rebuild (CalendarData *data)
{
  // Remove all day buttons (keep header rows: month header + weekday labels).
  GtkWidget *child = gtk_widget_get_first_child (data->grid);
  GtkWidget *next = NULL;
  for (child = gtk_widget_get_first_child (data->grid); child != NULL;
       child = next) {
    next = gtk_widget_get_next_sibling (child);
    int row = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (child), "row"));
    if (row >= 2) {
      gtk_grid_remove (GTK_GRID (data->grid), child);
    }
  }

  GDateTime *now = g_date_time_new_now_local ();
  int now_y = g_date_time_get_year (now);
  int now_m = g_date_time_get_month (now);
  int now_d = g_date_time_get_day_of_month (now);

  // First day of the selected month.
  GDateTime *first = g_date_time_new_local (data->selected_year,
                                            data->selected_month + 1, 1,
                                            0, 0, 0.0);
  const int first_dow_sun0 = g_date_time_get_day_of_week (first) % 7;
  const int lead =
      winome::compute_calendar_grid_lead_days (first_dow_sun0, data->week_start);
  GDateTime *iter = g_date_time_add_days (first, -lead);

  for (int row = 2; row < 8; row++) {
    for (int col = 0; col < 7; col++) {
      int y = g_date_time_get_year (iter);
      int m = g_date_time_get_month (iter);
      int d = g_date_time_get_day_of_month (iter);
      int iter_dow = g_date_time_get_day_of_week (iter);  // 1=Mon..7=Sun

      GtkWidget *button = gtk_button_new ();
      gchar label[8];
      snprintf (label, sizeof (label), "%d", d);
      gtk_button_set_label (GTK_BUTTON (button), label);

      gtk_widget_add_css_class (button, "calendar-day");
      gtk_widget_set_halign (button, GTK_ALIGN_CENTER);
      gtk_widget_set_valign (button, GTK_ALIGN_CENTER);
      const bool is_today = (y == now_y && m == now_m && d == now_d);
      const bool is_weekend = (iter_dow == 6 || iter_dow == 7);
      if (is_weekend)
        gtk_widget_add_css_class (button, "calendar-weekend");
      else
        gtk_widget_add_css_class (button, "calendar-weekday");
      if (is_today)
        gtk_widget_add_css_class (button, "calendar-today");
      else if (m != data->selected_month + 1)
        gtk_widget_add_css_class (button, "calendar-other-month");

      if (y == data->selected_year && m == data->selected_month + 1 &&
          d == data->selected_day) {
        gtk_widget_add_css_class (button, "selected");
        gtk_widget_set_state_flags (button, GTK_STATE_FLAG_SELECTED, FALSE);
      } else {
        gtk_widget_unset_state_flags (button, GTK_STATE_FLAG_SELECTED);
      }

      g_object_set_data (G_OBJECT (button), "row", GINT_TO_POINTER (row));
      g_object_set_data (G_OBJECT (button), "day", GINT_TO_POINTER (d));
      g_object_set_data (G_OBJECT (button), "month", GINT_TO_POINTER (m));
      g_object_set_data (G_OBJECT (button), "year", GINT_TO_POINTER (y));
      g_signal_connect (button, "clicked", G_CALLBACK (on_day_clicked), data);
      gtk_widget_set_focus_on_click (button, FALSE);

      gtk_grid_attach (GTK_GRID (data->grid), button, col, row, 1, 1);

      GDateTime *next_day = g_date_time_add_days (iter, 1);
      g_date_time_unref (iter);
      iter = next_day;
    }
  }

  g_date_time_unref (iter);
  g_date_time_unref (first);
  g_date_time_unref (now);

  update_today_button_reactive (data);
  update_events_heading (data);

  // Rebuilding day buttons destroys the clicked GtkButton; keep Windows-native
  // UISF_HIDEFOCUS behavior when focus-visible was off so clicking dates/months
  // never causes GTK4 to fall back onto a visible focus ring on another control.
  if (data->root != nullptr) {
    if (GtkRoot *root = gtk_widget_get_root (data->root)) {
      if (GTK_IS_WINDOW (root) &&
          !gtk_window_get_focus_visible (GTK_WINDOW (root))) {
        gtk_window_set_focus (GTK_WINDOW (root), nullptr);
        gtk_window_set_focus_visible (GTK_WINDOW (root), FALSE);
      }
    }
  }
}

GtkWidget *
winome_calendar_new (void)
{
  time_t now_ts = time (NULL);
  struct tm *now = localtime (&now_ts);

  CalendarData *data = g_new0 (CalendarData, 1);
  data->selected_year = now->tm_year + 1900;
  data->selected_month = now->tm_mon;
  data->selected_day = now->tm_mday;
  data->week_start = resolve_user_week_start_sun0 ();

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (box, "calendar");
  GtkEventController *scroll_ctrl = gtk_event_controller_scroll_new (
      static_cast<GtkEventControllerScrollFlags> (
          GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES |
          GTK_EVENT_CONTROLLER_SCROLL_DISCRETE));
  g_signal_connect (scroll_ctrl, "scroll", G_CALLBACK (on_calendar_scroll),
                    data);
  gtk_widget_add_controller (box, scroll_ctrl);

  data->grid = gtk_grid_new ();
  gtk_widget_add_css_class (data->grid, "calendar-grid");
  gtk_grid_set_column_homogeneous (GTK_GRID (data->grid), TRUE);
  gtk_box_append (GTK_BOX (box), data->grid);

  // Month header row: < back | label | forward >
  GtkWidget *top_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (top_box, "calendar-month-header");
  gtk_grid_attach (GTK_GRID (data->grid), top_box, 0, 0, 7, 1);
  g_object_set_data (G_OBJECT (top_box), "row", GINT_TO_POINTER (0));

  GtkWidget *back = create_icon_button (
      "pan-start-symbolic", 16,
      "calendar-change-month-back", "pager-button", "icon-button", "flat");
  g_signal_connect (back, "clicked", G_CALLBACK (on_prev_month), data);
  gtk_box_append (GTK_BOX (top_box), back);

  data->month_label = gtk_label_new ("");
  gtk_widget_add_css_class (data->month_label, "calendar-month-label");
  gtk_label_set_justify (GTK_LABEL (data->month_label), GTK_JUSTIFY_CENTER);
  gtk_widget_set_halign (data->month_label, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (data->month_label, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand (data->month_label, TRUE);
  gtk_box_append (GTK_BOX (top_box), data->month_label);

  GtkWidget *forward = create_icon_button (
      "pan-end-symbolic", 16,
      "calendar-change-month-forward", "pager-button", "icon-button", "flat");
  g_signal_connect (forward, "clicked", G_CALLBACK (on_next_month), data);
  gtk_box_append (GTK_BOX (top_box), forward);

  // Weekday labels row honoring locale week_start.
  for (int col = 0; col < 7; col++) {
    const int day_idx = (data->week_start + col) % 7;
    GtkWidget *heading = gtk_label_new (weekday_abbrev (day_idx));
    gtk_widget_add_css_class (heading, "calendar-day-heading");
    gtk_widget_set_halign (heading, GTK_ALIGN_CENTER);
    gtk_grid_attach (GTK_GRID (data->grid), heading, col, 1, 1, 1);
    g_object_set_data (G_OBJECT (heading), "row", GINT_TO_POINTER (1));
  }

  update_month_label (data);
  calendar_rebuild (data);

  GtkWidget *root = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_name (root, "calendarArea");
  data->root = root;

  // --- Left column: notifications / message list & DND controls ---
  GtkWidget *msg_list = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (msg_list, "message-list");
  gtk_widget_set_valign (msg_list, GTK_ALIGN_FILL);

  data->notif_header_slots_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_visible (data->notif_header_slots_box, FALSE);
  gtk_box_append (GTK_BOX (msg_list), data->notif_header_slots_box);

  GtkWidget *msg_view = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_add_css_class (msg_view, "message-view");
  data->message_view = msg_view;

  GtkWidget *msg_scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (msg_scroll),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height (
      GTK_SCROLLED_WINDOW (msg_scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (
      GTK_SCROLLED_WINDOW (msg_scroll), 360);
  gtk_widget_set_vexpand (msg_scroll, TRUE);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (msg_scroll), msg_view);
  gtk_widget_set_visible (msg_scroll, FALSE);
  data->message_scroll = msg_scroll;
  gtk_box_append (GTK_BOX (msg_list), msg_scroll);

  GtkWidget *placeholder = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (placeholder, "message-list-placeholder");
  gtk_widget_set_vexpand (placeholder, TRUE);
  gtk_widget_set_valign (placeholder, GTK_ALIGN_CENTER);
  gtk_widget_set_halign (placeholder, GTK_ALIGN_CENTER);
  data->placeholder = placeholder;

  GtkWidget *ph_icon = gtk_image_new_from_icon_name ("no-notifications-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (ph_icon), 96);
  gtk_box_append (GTK_BOX (placeholder), ph_icon);

  GtkWidget *ph_label = gtk_label_new (is_zh () ? "没有通知" : "No Notifications");
  gtk_box_append (GTK_BOX (placeholder), ph_label);
  gtk_box_append (GTK_BOX (msg_list), placeholder);

  GtkWidget *controls = gtk_box_new (GTK_ORIENTATION_HORIZONTAL,
                                   cal_msg_controls_spacing ());
  gtk_widget_add_css_class (controls, "message-list-controls");

  GtkWidget *dnd_label = gtk_label_new (is_zh () ? "勿扰模式" : "Do Not Disturb");
  gtk_box_append (GTK_BOX (controls), dnd_label);

  data->dnd_switch = gtk_switch_new ();
  gtk_widget_add_css_class (data->dnd_switch, "toggle-switch");
  gtk_widget_set_focus_on_click (data->dnd_switch, FALSE);
  gtk_widget_set_valign (data->dnd_switch, GTK_ALIGN_CENTER);
  g_signal_connect (data->dnd_switch, "state-set",
                    G_CALLBACK (on_datemenu_dnd_state_set), NULL);
  gtk_box_append (GTK_BOX (controls), data->dnd_switch);

  GtkWidget *ctrl_spacer = gtk_label_new ("");
  gtk_widget_set_hexpand (ctrl_spacer, TRUE);
  gtk_box_append (GTK_BOX (controls), ctrl_spacer);

  GtkWidget *clear_btn = gtk_button_new_with_label (is_zh () ? "清除" : "Clear");
  gtk_widget_add_css_class (clear_btn, "message-list-clear-button");
  gtk_widget_add_css_class (clear_btn, "button");
  gtk_widget_set_focus_on_click (clear_btn, FALSE);
  gtk_widget_set_visible (clear_btn, TRUE);
  gtk_widget_set_sensitive (clear_btn, FALSE);
  g_signal_connect (clear_btn, "clicked",
                    G_CALLBACK (on_clear_notifs_clicked), NULL);
  data->clear_btn = clear_btn;
  gtk_box_append (GTK_BOX (controls), clear_btn);
  gtk_box_append (GTK_BOX (msg_list), controls);

  gtk_box_append (GTK_BOX (root), msg_list);

  // --- Right column: today header, calendar grid, events & world clocks ---
  GtkWidget *cal_col = gtk_box_new (GTK_ORIENTATION_VERTICAL,
                                  cal_col_spacing ());
  gtk_widget_add_css_class (cal_col, "datemenu-calendar-column");

  GtkWidget *today_btn = gtk_button_new ();
  gtk_widget_add_css_class (today_btn, "datemenu-today-button");
  gtk_widget_set_focus_on_click (today_btn, FALSE);
  gtk_widget_set_can_focus (today_btn, FALSE);
  g_signal_connect (today_btn, "clicked",
                    G_CALLBACK (on_today_button_clicked), data);
  data->today_btn = today_btn;

  GtkWidget *today_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  data->day_header_label = gtk_label_new ("");
  gtk_widget_add_css_class (data->day_header_label, "day-label");
  gtk_widget_set_halign (data->day_header_label, GTK_ALIGN_START);
  gtk_box_append (GTK_BOX (today_box), data->day_header_label);

  data->date_header_label = gtk_label_new ("");
  gtk_widget_add_css_class (data->date_header_label, "date-label");
  gtk_widget_set_halign (data->date_header_label, GTK_ALIGN_START);
  gtk_box_append (GTK_BOX (today_box), data->date_header_label);
  gtk_button_set_child (GTK_BUTTON (today_btn), today_box);
  gtk_box_append (GTK_BOX (cal_col), today_btn);

  gtk_box_append (GTK_BOX (cal_col), box);

  GtkWidget *displays_scroll = gtk_scrolled_window_new ();
  gtk_widget_add_css_class (displays_scroll, "datemenu-displays-section");
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (displays_scroll),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height (
      GTK_SCROLLED_WINDOW (displays_scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (
      GTK_SCROLLED_WINDOW (displays_scroll), 240);

  GtkWidget *displays_box = gtk_box_new (GTK_ORIENTATION_VERTICAL,
                                       cal_displays_spacing ());
  gtk_widget_add_css_class (displays_box, "datemenu-displays-box");
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (displays_scroll),
                                 displays_box);

  GtkWidget *events_btn = gtk_button_new ();
  gtk_widget_add_css_class (events_btn, "events-button");
  gtk_widget_set_focus_on_click (events_btn, FALSE);
  g_signal_connect (events_btn, "clicked",
                    G_CALLBACK (on_events_or_clocks_clicked), NULL);

  GtkWidget *events_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (events_box, "events-box");
  GtkWidget *events_title = gtk_label_new (is_zh () ? "今天" : "Today");
  gtk_widget_add_css_class (events_title, "events-title");
  gtk_widget_set_halign (events_title, GTK_ALIGN_START);
  data->events_title_label = events_title;
  gtk_box_append (GTK_BOX (events_box), events_title);

  GtkWidget *events_list = gtk_box_new (GTK_ORIENTATION_VERTICAL,
                                      cal_events_list_spacing ());
  gtk_widget_add_css_class (events_list, "events-list");
  GtkWidget *events_ph = gtk_label_new (is_zh () ? "无事件" : "No Events");
  gtk_widget_add_css_class (events_ph, "event-placeholder");
  gtk_widget_set_halign (events_ph, GTK_ALIGN_START);
  gtk_box_append (GTK_BOX (events_list), events_ph);
  gtk_box_append (GTK_BOX (events_box), events_list);
  gtk_button_set_child (GTK_BUTTON (events_btn), events_box);
  gtk_box_append (GTK_BOX (displays_box), events_btn);

  GtkWidget *clocks_btn = gtk_button_new ();
  gtk_widget_add_css_class (clocks_btn, "world-clocks-button");
  gtk_widget_set_focus_on_click (clocks_btn, FALSE);
  g_signal_connect (clocks_btn, "clicked",
                    G_CALLBACK (on_events_or_clocks_clicked), NULL);

  GtkWidget *clocks_grid = gtk_grid_new ();
  gtk_widget_add_css_class (clocks_grid, "world-clocks-grid");
  gtk_grid_set_column_spacing (
      GTK_GRID (clocks_grid),
      lookup_cal_length ("world-clocks-button", "world-clocks-grid",
                         "spacing-columns", 12));
  gtk_grid_set_row_spacing (
      GTK_GRID (clocks_grid),
      lookup_cal_length ("world-clocks-button", "world-clocks-grid",
                         "spacing-rows", 6));

  GtkWidget *clocks_header = gtk_label_new (is_zh () ? "世界时钟" : "World Clocks");
  gtk_widget_add_css_class (clocks_header, "world-clocks-header");
  gtk_widget_set_halign (clocks_header, GTK_ALIGN_START);
  gtk_grid_attach (GTK_GRID (clocks_grid), clocks_header, 0, 0, 3, 1);

  GtkWidget *utc_city = gtk_label_new ("UTC");
  gtk_widget_add_css_class (utc_city, "world-clocks-city");
  gtk_widget_set_halign (utc_city, GTK_ALIGN_START);
  gtk_widget_set_valign (utc_city, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand (utc_city, TRUE);
  gtk_grid_attach (GTK_GRID (clocks_grid), utc_city, 0, 1, 1, 1);

  data->utc_time_label = gtk_label_new ("00:00");
  gtk_widget_add_css_class (data->utc_time_label, "world-clocks-time");
  gtk_widget_set_halign (data->utc_time_label, GTK_ALIGN_END);
  gtk_widget_set_valign (data->utc_time_label, GTK_ALIGN_CENTER);
  gtk_grid_attach (GTK_GRID (clocks_grid), data->utc_time_label, 1, 1, 1, 1);

  data->utc_offset_label = gtk_label_new ("");
  gtk_widget_add_css_class (data->utc_offset_label, "world-clocks-timezone");
  gtk_widget_set_halign (data->utc_offset_label, GTK_ALIGN_END);
  gtk_widget_set_valign (data->utc_offset_label, GTK_ALIGN_CENTER);
  gtk_grid_attach (GTK_GRID (clocks_grid), data->utc_offset_label, 2, 1, 1, 1);

  gtk_button_set_child (GTK_BUTTON (clocks_btn), clocks_grid);
  gtk_box_append (GTK_BOX (displays_box), clocks_btn);

  data->events_slots_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_visible (data->events_slots_box, FALSE);
  gtk_box_append (GTK_BOX (displays_box), data->events_slots_box);

  data->sidebar_slots_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_visible (data->sidebar_slots_box, FALSE);
  gtk_box_append (GTK_BOX (displays_box), data->sidebar_slots_box);

  gtk_box_append (GTK_BOX (cal_col), displays_scroll);
  gtk_box_append (GTK_BOX (root), cal_col);

  // Attach the CalendarData to the root widget so its lifetime matches.
  g_object_set_data_full (G_OBJECT (root), "calendar-data", data, g_free);
  g_calendar_instances.push_back (root);
  winome::notifications_add_listener (on_calendar_notifications_changed, root);
  g_signal_connect (root, "destroy", G_CALLBACK (on_calendar_destroy), NULL);

  rebuild_message_list (data, true);
  sync_calendar_declarative_slots (data, winome::plugin_host_snapshot_ui_slots ());
  update_today_button_reactive (data);
  update_events_heading (data);
  winome_calendar_refresh (root);

  return root;
}

void
winome_calendar_refresh_ui_slots (void)
{
  const auto all_slots = winome::plugin_host_snapshot_ui_slots ();
  for (GtkWidget *cal : g_calendar_instances) {
    if (cal == nullptr)
      continue;
    CalendarData *data = static_cast<CalendarData *> (
        g_object_get_data (G_OBJECT (cal), "calendar-data"));
    sync_calendar_declarative_slots (data, all_slots);
  }
}

void
winome_calendar_reset_to_today (GtkWidget *calendar)
{
  if (calendar == nullptr)
    return;
  CalendarData *data = static_cast<CalendarData *> (
      g_object_get_data (G_OBJECT (calendar), "calendar-data"));
  if (data == nullptr)
    return;
  GDateTime *now = g_date_time_new_now_local ();
  if (now == nullptr)
    return;
  const int y = g_date_time_get_year (now);
  const int m = g_date_time_get_month (now) - 1;
  const int d = g_date_time_get_day_of_month (now);
  g_date_time_unref (now);
  if (data->selected_year == y && data->selected_month == m &&
      data->selected_day == d) {
    return;
  }
  data->selected_year = y;
  data->selected_month = m;
  data->selected_day = d;
  update_month_label (data);
  calendar_rebuild (data);
}

void
winome_calendar_refresh (GtkWidget *calendar)
{
  if (calendar == nullptr)
    return;
  CalendarData *data = static_cast<CalendarData *> (
      g_object_get_data (G_OBJECT (calendar), "calendar-data"));
  if (data == nullptr)
    return;

  GDateTime *now = g_date_time_new_now_local ();
  if (now != nullptr) {
    int dow = g_date_time_get_day_of_week (now); // 1=Mon..7=Sun
    static const char *zh_days[] = {"星期一", "星期二", "星期三", "星期四",
                                    "星期五", "星期六", "星期日"};
    static const char *en_days[] = {"Monday", "Tuesday", "Wednesday",
                                    "Thursday", "Friday", "Saturday", "Sunday"};
    int idx = (dow >= 1 && dow <= 7) ? (dow - 1) : 0;

    set_cal_label_if_changed (data->day_header_label,
                              is_zh () ? zh_days[idx] : en_days[idx]);

    if (data->date_header_label != nullptr) {
      int y = g_date_time_get_year (now);
      int m = g_date_time_get_month (now);
      int d = g_date_time_get_day_of_month (now);
      gchar date_buf[64];
      if (is_zh ()) {
        snprintf (date_buf, sizeof (date_buf), "%d年%d月%d日", y, m, d);
      } else {
        int m_idx = (m >= 1 && m <= 12) ? (m - 1) : 0;
        snprintf (date_buf, sizeof (date_buf), "%s %d, %d",
                  month_name (m_idx), d, y);
      }
      set_cal_label_if_changed (data->date_header_label, date_buf);
    }
    if (data->utc_offset_label != nullptr) {
      const GTimeSpan rel_mins = -g_date_time_get_utc_offset (now) / G_TIME_SPAN_MINUTE;
      const int total_mins = static_cast<int> (rel_mins);
      const char sign = total_mins > 0 ? '+' : (total_mins < 0 ? '-' : '\0');
      const int abs_mins = total_mins < 0 ? -total_mins : total_mins;
      const int h = abs_mins / 60;
      const int m = abs_mins % 60;
      gchar off_buf[32];
      if (total_mins == 0) {
        snprintf (off_buf, sizeof (off_buf), "0h");
      } else if (m == 0) {
        snprintf (off_buf, sizeof (off_buf), "%c%dh", sign, h);
      } else {
        snprintf (off_buf, sizeof (off_buf), "%c%dh%02d", sign, h, m);
      }
      set_cal_label_if_changed (data->utc_offset_label, off_buf);
    }
    g_date_time_unref (now);
  }

  if (data->utc_time_label != nullptr) {
    GDateTime *utc = g_date_time_new_now_utc ();
    if (utc != nullptr) {
      gchar utc_buf[16];
      snprintf (utc_buf, sizeof (utc_buf), "%02d:%02d",
                g_date_time_get_hour (utc), g_date_time_get_minute (utc));
      set_cal_label_if_changed (data->utc_time_label, utc_buf);
      g_date_time_unref (utc);
    }
  }

  if (data->dnd_switch != nullptr) {
    bool dnd_on = false;
    if (winome::get_do_not_disturb (&dnd_on)) {
      gboolean want = dnd_on ? TRUE : FALSE;
      if (gtk_switch_get_active (GTK_SWITCH (data->dnd_switch)) != want) {
        g_signal_handlers_block_by_func (data->dnd_switch,
            (gpointer) on_datemenu_dnd_state_set, NULL);
        gtk_switch_set_active (GTK_SWITCH (data->dnd_switch), want);
        gtk_switch_set_state (GTK_SWITCH (data->dnd_switch), want);
        g_signal_handlers_unblock_by_func (data->dnd_switch,
            (gpointer) on_datemenu_dnd_state_set, NULL);
      }
    }
  }

  winome::notifications_request_sync_async ();
  rebuild_message_list (data, false);
}
