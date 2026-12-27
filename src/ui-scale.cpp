// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "ui-scale.h"

#include "config.h"
#include "monitor-manager.h"

#include <gdk/win32/gdkwin32.h>

#include <atomic>

namespace winome {
namespace {

std::atomic<int> g_tablet_mode_cached{-1};  // -1 = uninitialized, 0 = desktop, 1 = tablet

bool probe_live_tablet_mode() {
  const bool touch_enabled = get_config().touch_gestures_enabled;
  const int slate_metric = GetSystemMetrics(SM_CONVERTIBLESLATEMODE);
  const int digitizer = GetSystemMetrics(SM_DIGITIZER);

  bool reg_tablet_mode = false;
  DWORD reg_val = 0;
  DWORD reg_size = sizeof(reg_val);
  if (RegGetValueW(
          HKEY_CURRENT_USER,
          L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\ImmersiveShell",
          L"TabletMode", RRF_RT_REG_DWORD, nullptr, &reg_val,
          &reg_size) == ERROR_SUCCESS) {
    reg_tablet_mode = (reg_val != 0);
  }

  bool has_rotation_sensor = false;
  AR_STATE ar_state = AR_NOSENSOR;
  if (GetAutoRotationState(&ar_state)) {
    const unsigned int flags = static_cast<unsigned int>(ar_state);
    has_rotation_sensor =
        ((flags & (static_cast<unsigned int>(AR_NOSENSOR) |
                   static_cast<unsigned int>(AR_NOT_SUPPORTED))) == 0);
  }

  return evaluate_tablet_slate_mode(slate_metric, digitizer, touch_enabled,
                                    reg_tablet_mode, has_rotation_sensor);
}

}  // namespace

// --- WinomeUiScaleBin (GTK4 whole-UI GskTransform scale container) -----------

struct WinomeUiScaleBin {
  GtkWidget parent_instance;
  GtkWidget* child;
  double scale;
};

struct WinomeUiScaleBinClass {
  GtkWidgetClass parent_class;
};

#define WINOME_TYPE_UI_SCALE_BIN (winome_ui_scale_bin_get_type())
#define WINOME_UI_SCALE_BIN(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), WINOME_TYPE_UI_SCALE_BIN, WinomeUiScaleBin))

G_DEFINE_TYPE(WinomeUiScaleBin, winome_ui_scale_bin, GTK_TYPE_WIDGET)

static void winome_ui_scale_bin_measure(GtkWidget* widget,
                                        GtkOrientation orientation,
                                        int for_size,
                                        int* minimum,
                                        int* natural,
                                        int* minimum_baseline,
                                        int* natural_baseline) {
  WinomeUiScaleBin* self = WINOME_UI_SCALE_BIN(widget);
  int min_v = 0;
  int nat_v = 0;
  if (self->child != nullptr && gtk_widget_should_layout(self->child)) {
    const double s = self->scale;
    if (std::fabs(s - 1.0) < 0.005) {
      gtk_widget_measure(self->child, orientation, for_size, &min_v, &nat_v,
                         minimum_baseline, natural_baseline);
      if (minimum)
        *minimum = min_v;
      if (natural)
        *natural = std::max(min_v, nat_v);
      return;
    }
    const int child_for =
        (for_size > 0) ? std::max(1, static_cast<int>(std::floor(for_size / s)))
                       : -1;
    int cmin = 0;
    int cnat = 0;
    gtk_widget_measure(self->child, orientation, child_for, &cmin, &cnat,
                       nullptr, nullptr);
    min_v = static_cast<int>(std::ceil(static_cast<double>(cmin) * s));
    nat_v = std::max(min_v,
                     static_cast<int>(std::ceil(static_cast<double>(cnat) * s)));
  }
  if (minimum)
    *minimum = min_v;
  if (natural)
    *natural = nat_v;
  if (minimum_baseline)
    *minimum_baseline = -1;
  if (natural_baseline)
    *natural_baseline = -1;
}

static void winome_ui_scale_bin_size_allocate(GtkWidget* widget,
                                              int width,
                                              int height,
                                              int baseline) {
  WinomeUiScaleBin* self = WINOME_UI_SCALE_BIN(widget);
  if (self->child == nullptr || !gtk_widget_should_layout(self->child))
    return;

  const double s = self->scale;
  if (std::fabs(s - 1.0) < 0.005) {
    gtk_widget_allocate(self->child, width, height, baseline, nullptr);
    return;
  }

  const int cw = std::max(1, static_cast<int>(std::lround(width / s)));
  const int ch = std::max(1, static_cast<int>(std::lround(height / s)));
  GskTransform* xform =
      gsk_transform_scale(nullptr, static_cast<float>(s), static_cast<float>(s));
  gtk_widget_allocate(self->child, cw, ch, -1, xform);
}

static void winome_ui_scale_bin_dispose(GObject* object) {
  WinomeUiScaleBin* self = WINOME_UI_SCALE_BIN(object);
  g_clear_pointer(&self->child, gtk_widget_unparent);
  G_OBJECT_CLASS(winome_ui_scale_bin_parent_class)->dispose(object);
}

static void winome_ui_scale_bin_init(WinomeUiScaleBin* self) {
  self->child = nullptr;
  self->scale = 1.0;
}

static void winome_ui_scale_bin_class_init(WinomeUiScaleBinClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = winome_ui_scale_bin_dispose;
  GtkWidgetClass* wclass = GTK_WIDGET_CLASS(klass);
  wclass->measure = winome_ui_scale_bin_measure;
  wclass->size_allocate = winome_ui_scale_bin_size_allocate;
}

bool ui_scale_is_tablet_mode() {
  int cur = g_tablet_mode_cached.load(std::memory_order_acquire);
  if (cur < 0) {
    const bool live = probe_live_tablet_mode();
    g_tablet_mode_cached.store(live ? 1 : 0, std::memory_order_release);
    return live;
  }
  return cur != 0;
}

bool ui_scale_refresh_tablet_mode() {
  const int prev = g_tablet_mode_cached.load(std::memory_order_acquire);
  const int next = probe_live_tablet_mode() ? 1 : 0;
  g_tablet_mode_cached.store(next, std::memory_order_release);
  return prev >= 0 && prev != next;
}

MonitorUiScale ui_scale_for_monitor(HMONITOR mon, int gdk_scale_hint) {
  if (mon == nullptr)
    mon = monitor_manager_primary_monitor();
  const UINT dpi = monitor_manager_dpi_for_monitor(mon);
  return compute_monitor_ui_scale(dpi, gdk_scale_hint, ui_scale_is_tablet_mode());
}

MonitorUiScale ui_scale_for_widget(GtkWidget* widget) {
  HMONITOR mon = nullptr;
  int gdk_scale = 0;
  if (widget != nullptr && GTK_IS_WIDGET(widget)) {
    gdk_scale = gtk_widget_get_scale_factor(widget);
    mon = monitor_manager_monitor_for_widget(widget);
  }
  return ui_scale_for_monitor(mon, gdk_scale);
}

GtkWidget* winome_ui_scale_bin_new(GtkWidget* child) {
  GtkWidget* w = GTK_WIDGET(g_object_new(WINOME_TYPE_UI_SCALE_BIN, nullptr));
  if (child != nullptr)
    winome_ui_scale_bin_set_child(w, child);
  return w;
}

void winome_ui_scale_bin_set_child(GtkWidget* bin, GtkWidget* child) {
  if (bin == nullptr || !G_TYPE_CHECK_INSTANCE_TYPE(bin, WINOME_TYPE_UI_SCALE_BIN))
    return;
  WinomeUiScaleBin* self = WINOME_UI_SCALE_BIN(bin);
  if (self->child == child)
    return;
  g_clear_pointer(&self->child, gtk_widget_unparent);
  self->child = child;
  if (self->child != nullptr)
    gtk_widget_set_parent(self->child, bin);
  gtk_widget_queue_resize(bin);
}

GtkWidget* winome_ui_scale_bin_get_child(GtkWidget* bin) {
  if (bin == nullptr || !G_TYPE_CHECK_INSTANCE_TYPE(bin, WINOME_TYPE_UI_SCALE_BIN))
    return nullptr;
  return WINOME_UI_SCALE_BIN(bin)->child;
}

void winome_ui_scale_bin_set_scale(GtkWidget* bin, double scale) {
  if (bin == nullptr || !G_TYPE_CHECK_INSTANCE_TYPE(bin, WINOME_TYPE_UI_SCALE_BIN))
    return;
  WinomeUiScaleBin* self = WINOME_UI_SCALE_BIN(bin);
  double clamped = std::clamp(scale, 0.5, 3.0);
  if (std::fabs(clamped - 1.0) < 0.01)
    clamped = 1.0;
  if (std::fabs(self->scale - clamped) < 0.002)
    return;
  self->scale = clamped;
  gtk_widget_queue_resize(bin);
  gtk_widget_queue_draw(bin);
}

double winome_ui_scale_bin_get_scale(GtkWidget* bin) {
  if (bin == nullptr || !G_TYPE_CHECK_INSTANCE_TYPE(bin, WINOME_TYPE_UI_SCALE_BIN))
    return 1.0;
  return WINOME_UI_SCALE_BIN(bin)->scale;
}

double winome_ui_scale_bin_sync_for_monitor(GtkWidget* bin, HMONITOR mon) {
  if (bin == nullptr || !G_TYPE_CHECK_INSTANCE_TYPE(bin, WINOME_TYPE_UI_SCALE_BIN))
    return 1.0;
  const int gdk_scale = gtk_widget_get_scale_factor(bin);
  const MonitorUiScale s = ui_scale_for_monitor(mon, gdk_scale);
  winome_ui_scale_bin_set_scale(bin, s.residual_scale);
  return s.residual_scale;
}

}  // namespace winome
