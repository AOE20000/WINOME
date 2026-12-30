<div align="center">

# WINOME

**A native Windows GNOME desktop environment built with GTK4**

<p>
  <img alt="Platform" src="https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-3584e4?style=flat" />
  <img alt="GTK4" src="https://img.shields.io/badge/GTK-4-4a86cf?style=flat&logo=gtk&logoColor=white" />
  <img alt="libadwaita" src="https://img.shields.io/badge/UI-libadwaita-3584e4?style=flat&logo=gnome&logoColor=white" />
  <a href="LICENSE"><img alt="License" src="https://img.shields.io/github/license/AOE20000/WINOME?style=flat&color=2ec27e" /></a>
  <a href="https://github.com/AOE20000/WINOME/releases"><img alt="Release" src="https://img.shields.io/github/v/release/AOE20000/WINOME?style=flat&include_prereleases&color=1c71d8" /></a>
</p>

<p>
  <a href="README.md">简体中文</a> | <strong>English</strong> | <a href="README.ja.md">日本語</a>
</p>

<img width="100%" alt="WINOME desktop and Activities Overview screenshot" src="docs/最新状态.png" />

</div>

---

## Common Shortcuts

| Shortcut / Gesture | Action |
|---|---|
| <kbd>Win</kbd> / Top-left hot corner | Open GNOME Overview |
| <kbd>Win</kbd> × 2 (double-tap within 550ms) | Open App Grid |
| <kbd>Win</kbd> + <kbd>Tab</kbd> / <kbd>Ctrl</kbd> + <kbd>Esc</kbd> | Open Windows Start Menu |
| <kbd>Win</kbd> + <kbd>PgUp</kbd> / <kbd>PgDn</kbd> | Switch to previous / next workspace |
| <kbd>Win</kbd> + <kbd>Shift</kbd> + <kbd>PgUp</kbd> / <kbd>PgDn</kbd> | Move current window to adjacent workspace and follow |
| <kbd>Alt</kbd> + <kbd>F2</kbd> | Open standalone GNOME Run dialog (<kbd>Ctrl</kbd> + <kbd>Enter</kbd> launches an always-on-top terminal; supports `r` / `restart` / `rt` / `reload` / `quit` / `debugexit` / `settings`, plus `lg` in Developer Mode) |
| <kbd>Win</kbd> + <kbd>X</kbd> | Passes through to the native Windows menu by default (enable GNOME-style menu in Settings) |
| <kbd>Shift</kbd> + Scroll / Two-finger swipe (in Overview) | Preview multi-monitor workspaces; click a window to move it to the current monitor |

> All WINOME global shortcuts can be viewed, rebound, disabled, or reset in **Settings → Keyboard → View and Customize Shortcuts** (<kbd>Ctrl</kbd>+<kbd>Win</kbd>+<kbd>Alt</kbd>+<kbd>K</kbd> Emergency Panic Exit remains built-in and protected).

---

## Building from Source

Requirements: Windows 10/11 x64 + **MSYS2 UCRT64** (GTK4, libadwaita, GCC, Meson, Ninja, Python 3). For detailed instructions and known build issues, see the [Development Environment & Build Guide](docs/build-and-env.md).

```bash
./build.sh release                      # Production build (LTO + NDEBUG -> build-release/bin/)
./build.sh test                         # Default test build (debugoptimized -> build/bin/, supports live timestamped hot-swap)
meson test -C build --print-errorlogs   # Run unit tests
./package.sh                            # Create portable package (dist/WINOME-win64-portable.zip)
```

---

## Directory Structure & Documentation

```text
.
├── src/        # GTK4 desktop shell (winome.exe: top bar, overview, dialogs, plugin host, DEV module engine & IPC)
├── settings/   # GNOME Settings (winome-settings.exe: Medium IL, GTK4 + libadwaita)
├── fonts/      # Cross-process isolated font library (libwinome-fonts: Windows native font by default, optional Adwaita Sans)
├── i18n/       # Internationalization static library (libwinome-i18n, shared by shell and settings)
├── worker/     # Background worker (winome-worker.exe: system status, Explorer integration, media indexing & shared services)
├── ctl/        # CLI tool (winome-ctl.exe: status inspection, debug commands & direct worker connection)
├── st-compat/  # GNOME St CSS style parsing engine
├── tests/      # Unit tests, Settings smoke / license gates, and CSS conversion tests
├── tools/      # CSS conversion & lint scripts, version sync, hot-swap & idle wake-rate test scripts
├── examples/   # Plugin sample (sysmon-sample)
├── docs/       # Technical documentation and static project website
├── extracted/  # Upstream GNOME Shell styles and algorithm references
├── build.sh    # Multi-profile build script (release / test / debug, unified output to build*/bin/)
└── package.sh  # Portable package build script
```

See the full documentation index in [**docs/README.md**](docs/README.md) *(currently in Chinese)*:

| Document | Description |
|---|---|
| [Development Environment & Build Guide](docs/build-and-env.md) | Setting up MSYS2 UCRT64, building & packaging, version sync, and idle wake-rate testing |
| [System Architecture](docs/architecture.md) | Startup & self-healing flow, background process isolation, shared services, Activities Overview, and multi-monitor workspaces |
| [Theme & UI Specification](docs/theme-and-ui.md) | Upstream GNOME dual-CSS pipeline, build-time style checks, and animation guidelines |
| [Developer Channel & Debugging](docs/dev-channel.md) | Developer mode, Looking Glass, `winome-ctl` protocol, and automated testing |
| [Plugin Development Guide](docs/plugin-development.md) | Third-party plugin & extension guide (slots, widgets, collapsible menus, and host events) |
| [Engineering Constraints & Pitfalls](docs/pitfalls.md) | Win32 / GTK4 / GCC LTO engineering constraints and lessons learned |
| [Long-Term Roadmap](docs/long-term-plan.md) | Long-term roadmap and future plans |

---

## License

This project is licensed under **`GPL-2.0-only`**. See [LICENSE](LICENSE) and [THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES) for details.

## Acknowledgments

- [GNOME Shell](https://gitlab.gnome.org/GNOME/gnome-shell)
- [WinOverview](https://github.com/valinet/WinOverview)
- [Seelen-UI](https://github.com/eythaann/Seelen-UI)
- [WinRust](https://github.com/Lemxy/WinRust)
