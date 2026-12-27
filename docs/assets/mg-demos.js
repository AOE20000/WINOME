/* SPDX-License-Identifier: GPL-2.0-only
 * WINOME Redesigned Interactive Dual-Display Motion Graphics Backdrop
 *
 * Authentic GNOME Shell / libadwaita 60fps canvas choreography driven by
 * scroll progress (with offscreen-cached Adwaita geometric wallpapers):
 *   Phase 0 (0.00-0.07): Desktop Idle (rich apps + crisp GNOME top bar)
 *   Phase 1 (0.07-0.19): Activities Overview (30px DComp cards + shadow + Search + Hover HUD + Dash)
 *   Phase 2 (0.19-0.30): Multi-Monitor Workspaces (3 live modes)
 *   Phase 3 (0.30-0.40): Remote Monitor Workspace Peek (vertical 1:1 slide of Display 2 inside Display 1)
 *   Phase 4 (0.40-0.47): Cross-Monitor Window Drag arc
 *   Phase 5 (0.47-0.57): App Grid (15% top workspace strip + 5x2 tiles + 2x2 Folder tile + page dots)
 *   Phase 6 (0.57-0.70): Top Bar Popovers (Quick Settings w/ sliders & Rotate + DateMenu w/ SMTC & Calendar)
 *   Phase 7 (0.70+):     Settled desktop backdrop (RAF halts for 0% idle CPU while reading docs/FAQ)
 */
(function () {
  "use strict";

  const clamp = (v, a = 0, b = 1) => Math.max(a, Math.min(b, v));
  const lerp = (a, b, t) => a + (b - a) * t;
  const smoothstep = (e0, e1, x) => {
    const t = clamp((x - e0) / (e1 - e0), 0, 1);
    return t * t * (3 - 2 * t);
  };
  const easeOutCubic = (t) => 1 - Math.pow(1 - clamp(t, 0, 1), 3);

  const DEMO_END_T = 0.70;

  class WinomeOverviewBackdrop {
    constructor(canvasEl) {
      this.canvas = canvasEl;
      this.ctx = canvasEl ? canvasEl.getContext("2d") : null;
      this.hudPhaseEl = document.getElementById("hudPhase");
      this.hudFillEl = document.getElementById("hudFill");
      this.hudHintEl = document.getElementById("hudHint");

      this.theme = document.documentElement.getAttribute("data-theme") || "dark";
      this.lang = "zh";
      this.mode = "independent"; // independent | primary | span
      this.paused = false;
      this.reducedMotion =
        window.matchMedia &&
        window.matchMedia("(prefers-reduced-motion: reduce)").matches;

      this.cw = 1120;
      this.ch = 680;
      this.dpr = 1;
      this.targetProgress = 0;
      this.smoothProgress = 0;
      this.time = 0;
      this.rafId = 0;
      this.wallCache = {};

      if (!this.canvas || !this.ctx) return;

      this.onResize = this.resize.bind(this);
      this.onScroll = this.updateScrollTarget.bind(this);
      this.onVisibility = () => {
        if (document.visibilityState === "hidden") this.stop();
        else if (!this.paused && this.targetProgress < DEMO_END_T) this.start();
      };

      window.addEventListener("resize", this.onResize, { passive: true });
      window.addEventListener("scroll", this.onScroll, { passive: true });
      document.addEventListener("visibilitychange", this.onVisibility);

      this.resize();
      this.updateScrollTarget();
      this.smoothProgress = this.targetProgress;
      this.start();
    }

    setTheme(theme) {
      this.theme = theme === "light" ? "light" : "dark";
      this.wallCache = {};
      this.drawFrame();
    }

    setLang(lang) {
      this.lang = lang === "en" ? "en" : "zh";
      this.updateHud(this.smoothProgress);
      this.drawFrame();
    }

    setMode(mode) {
      if (mode === "independent" || mode === "primary" || mode === "span") {
        this.mode = mode;
        this.updateHud(this.smoothProgress);
        this.drawFrame();
      }
    }

    setPaused(flag) {
      this.paused = Boolean(flag);
      if (this.paused) {
        this.stop();
      } else {
        this.updateScrollTarget();
        if (this.targetProgress < DEMO_END_T) this.start();
      }
    }

    resize() {
      if (!this.canvas) return;
      const rect = this.canvas.getBoundingClientRect();
      this.cw = Math.max(320, rect.width || 1120);
      this.ch = Math.max(240, rect.height || 680);
      this.dpr = Math.min(window.devicePixelRatio || 1, 2);
      this.canvas.width = Math.round(this.cw * this.dpr);
      this.canvas.height = Math.round(this.ch * this.dpr);
      this.wallCache = {};
      this.drawFrame();
    }

    updateScrollTarget() {
      if (this.paused) return;
      const docEl = document.documentElement;
      const maxScroll = Math.max(1, docEl.scrollHeight - window.innerHeight);
      this.targetProgress = clamp(window.scrollY / maxScroll, 0, 1);
      if (this.reducedMotion) {
        this.smoothProgress = this.targetProgress;
        this.drawFrame();
        return;
      }

      if (this.targetProgress >= DEMO_END_T) {
        if (this.smoothProgress < DEMO_END_T) this.smoothProgress = DEMO_END_T;
        this.drawFrame();
        this.stop();
      } else if (!this.paused) {
        this.start();
      }
    }

    start() {
      if (this.rafId || this.paused) return;
      if (this.reducedMotion) {
        this.drawFrame();
        return;
      }
      const tick = () => {
        this.rafId = requestAnimationFrame(tick);
        this.time += 0.016;
        this.smoothProgress += (this.targetProgress - this.smoothProgress) * 0.12;
        this.drawFrame();
      };
      this.rafId = requestAnimationFrame(tick);
    }

    stop() {
      if (this.rafId) {
        cancelAnimationFrame(this.rafId);
        this.rafId = 0;
      }
    }

    getPalette() {
      const hig = [
        "#3584e4", // Blue 3
        "#2ec27e", // Green 4
        "#f5c211", // Yellow 5
        "#ff7800", // Orange 3
        "#e01b24", // Red 3
        "#9141ac", // Purple 3
        "#1c71d8", // Blue 4
        "#26a269", // Green 5
        "#c061cb", // Purple 2
        "#e66100"  // Orange 4
      ];
      if (this.theme === "light") {
        return {
          isLight: true,
          bezelFrame: "#e8e8ec",
          bezelInner: "#d4d4dc",
          bezelBorder: "rgba(0, 0, 0, 0.16)",
          stand: "rgba(0, 0, 0, 0.09)",
          shellBg: "#242428",
          topBar: "#000000",
          topBarOv: "#222226",
          topBarText: "#ffffff",
          winBg: "#ffffff",
          winSurface: "#f6f5f4",
          winBar: "#ebebee",
          winBorder: "rgba(0, 0, 0, 0.14)",
          winLine: "rgba(30, 30, 34, 0.15)",
          winLineStrong: "rgba(30, 30, 34, 0.32)",
          termBg: "#1e1f24",
          termBar: "#2b2c33",
          codeBg: "#fafafc",
          codeSide: "#eeeef2",
          accent: "#3584e4",
          accentPill: "#1c71d8",
          accentSoft: "rgba(53, 132, 228, 0.18)",
          accent2: "#26a269",
          accent3: "#e5a50a",
          accent4: "#9141ac",
          dashBg: "rgba(32, 32, 36, 0.84)",
          dashBorder: "rgba(255, 255, 255, 0.14)",
          popoverBg: "#ffffff",
          popoverCard: "#f2f2f5",
          popoverBorder: "rgba(0, 0, 0, 0.11)",
          popoverText: "#1e1e20",
          popoverSub: "#6e6d74",
          searchBg: "rgba(255, 255, 255, 0.16)",
          searchBorder: "rgba(255, 255, 255, 0.24)",
          label: "#5e5c64",
          shadow: "rgba(0, 0, 0, 0.18)",
          cardShadow: "rgba(0, 0, 0, 0.36)",
          hig
        };
      }
      return {
        isLight: false,
        bezelFrame: "#19191d",
        bezelInner: "#0f0f12",
        bezelBorder: "rgba(255, 255, 255, 0.13)",
        stand: "rgba(255, 255, 255, 0.06)",
        shellBg: "#222226",
        topBar: "#000000",
        topBarOv: "#222226",
        topBarText: "#ffffff",
        winBg: "#242428",
        winSurface: "#2c2c31",
        winBar: "#303036",
        winBorder: "rgba(255, 255, 255, 0.11)",
        winLine: "rgba(255, 255, 255, 0.13)",
        winLineStrong: "rgba(255, 255, 255, 0.28)",
        termBg: "#17181d",
        termBar: "#26272e",
        codeBg: "#1e1f26",
        codeSide: "#252630",
        accent: "#3584e4",
        accentPill: "#3584e4",
        accentSoft: "rgba(120, 174, 237, 0.22)",
        accent2: "#2ec27e",
        accent3: "#f5c211",
        accent4: "#c061cb",
        dashBg: "rgba(44, 44, 50, 0.88)",
        dashBorder: "rgba(255, 255, 255, 0.12)",
        popoverBg: "#2c2c31",
        popoverCard: "#38383f",
        popoverBorder: "rgba(255, 255, 255, 0.12)",
        popoverText: "#ededef",
        popoverSub: "#a0a0a8",
        searchBg: "rgba(255, 255, 255, 0.11)",
        searchBorder: "rgba(255, 255, 255, 0.16)",
        label: "#9a999e",
        shadow: "rgba(0, 0, 0, 0.52)",
        cardShadow: "rgba(0, 0, 0, 0.62)",
        hig
      };
    }

    // Pre-render crisp GNOME 47/48 Adwaita-inspired layered geometric wallpapers
    // onto small offscreen canvases so every animation frame stays < 1ms.
    getWallpaperCanvas(variant) {
      const key = `${this.theme}_${variant}`;
      if (this.wallCache[key]) return this.wallCache[key];

      const W = 480;
      const H = 300;
      const off = document.createElement("canvas");
      off.width = W;
      off.height = H;
      const c = off.getContext("2d");

      const light = this.theme === "light";
      const baseGrad = c.createLinearGradient(0, 0, W, H);
      if (variant === 0) {
        // Adwaita Blue-Indigo geometric folds
        if (light) {
          baseGrad.addColorStop(0, "#62a0ea");
          baseGrad.addColorStop(0.52, "#3584e4");
          baseGrad.addColorStop(1, "#1c71d8");
        } else {
          baseGrad.addColorStop(0, "#142744");
          baseGrad.addColorStop(0.5, "#1a355c");
          baseGrad.addColorStop(1, "#0f1e35");
        }
      } else {
        // Adwaita Teal-Emerald / Warm Dusk folds for Workspace 2 / Secondary
        if (light) {
          baseGrad.addColorStop(0, "#57e389");
          baseGrad.addColorStop(0.52, "#33d17a");
          baseGrad.addColorStop(1, "#26a269");
        } else {
          baseGrad.addColorStop(0, "#12343b");
          baseGrad.addColorStop(0.52, "#19434d");
          baseGrad.addColorStop(1, "#112334");
        }
      }
      c.fillStyle = baseGrad;
      c.fillRect(0, 0, W, H);

      // Luminous folded ribbon 1 (diagonal sweep)
      c.save();
      const g1 = c.createLinearGradient(0, H * 0.1, W, H * 0.9);
      if (variant === 0) {
        g1.addColorStop(0, light ? "rgba(153,193,241,0.72)" : "rgba(53,132,228,0.52)");
        g1.addColorStop(0.5, light ? "rgba(255,255,255,0.28)" : "rgba(120,174,237,0.26)");
        g1.addColorStop(1, light ? "rgba(26,95,180,0.45)" : "rgba(20,40,80,0.55)");
      } else {
        g1.addColorStop(0, light ? "rgba(143,240,164,0.68)" : "rgba(46,194,126,0.44)");
        g1.addColorStop(0.5, light ? "rgba(255,255,255,0.25)" : "rgba(98,160,234,0.24)");
        g1.addColorStop(1, light ? "rgba(26,95,180,0.34)" : "rgba(16,44,62,0.55)");
      }
      c.beginPath();
      c.moveTo(-20, H * 0.72);
      c.bezierCurveTo(W * 0.28, H * 0.22, W * 0.62, H * 0.86, W + 20, H * 0.18);
      c.lineTo(W + 20, H + 20);
      c.lineTo(-20, H + 20);
      c.closePath();
      c.fillStyle = g1;
      c.fill();

      // Luminous folded ribbon 2 (crisp architectural facet)
      const g2 = c.createLinearGradient(W * 0.2, 0, W * 0.9, H);
      if (variant === 0) {
        g2.addColorStop(0, light ? "rgba(255,255,255,0.46)" : "rgba(98,160,234,0.34)");
        g2.addColorStop(0.55, light ? "rgba(98,160,234,0.20)" : "rgba(145,65,172,0.22)");
        g2.addColorStop(1, "rgba(0,0,0,0.18)");
      } else {
        g2.addColorStop(0, light ? "rgba(255,255,255,0.42)" : "rgba(87,227,137,0.28)");
        g2.addColorStop(0.55, light ? "rgba(53,132,228,0.22)" : "rgba(245,194,17,0.16)");
        g2.addColorStop(1, "rgba(0,0,0,0.22)");
      }
      c.beginPath();
      c.moveTo(W * 0.18, -10);
      c.bezierCurveTo(W * 0.45, H * 0.48, W * 0.74, H * 0.24, W + 20, H * 0.64);
      c.lineTo(W + 20, -10);
      c.closePath();
      c.fillStyle = g2;
      c.fill();

      // Subtle glowing orb highlight (GNOME 46/48 glass lens depth)
      const orb = c.createRadialGradient(
        W * (variant === 0 ? 0.74 : 0.30),
        H * 0.34,
        6,
        W * (variant === 0 ? 0.74 : 0.30),
        H * 0.34,
        W * 0.46
      );
      orb.addColorStop(
        0,
        variant === 0
          ? (light ? "rgba(255,255,255,0.36)" : "rgba(120,174,237,0.30)")
          : (light ? "rgba(255,255,255,0.34)" : "rgba(87,227,137,0.24)")
      );
      orb.addColorStop(1, "rgba(0,0,0,0)");
      c.fillStyle = orb;
      c.fillRect(0, 0, W, H);
      c.restore();

      this.wallCache[key] = off;
      return off;
    }

    roundRect(x, y, w, h, r) {
      const ctx = this.ctx;
      const rr = Math.max(0, Math.min(r, w / 2, h / 2));
      ctx.beginPath();
      ctx.moveTo(x + rr, y);
      ctx.arcTo(x + w, y, x + w, y + h, rr);
      ctx.arcTo(x + w, y + h, x, y + h, rr);
      ctx.arcTo(x, y + h, x, y, rr);
      ctx.arcTo(x, y, x + w, y, rr);
      ctx.closePath();
    }

    // Draw rich, recognizable miniature GNOME/Windows app windows
    drawMiniWindow(x, y, w, h, p, kind, accentColor, alpha = 1, showHoverHud = 0) {
      if (alpha <= 0.01 || w < 8 || h < 8) return;
      const ctx = this.ctx;
      const isTerm = kind === "terminal";
      const isCode = kind === "code";
      const isBrowser = kind === "browser";
      const barH = clamp(h * 0.13, 12, 17);

      ctx.save();
      ctx.globalAlpha *= alpha;

      // Soft elevation shadow
      ctx.shadowColor = p.shadow;
      ctx.shadowBlur = 16;
      ctx.shadowOffsetY = 6;
      this.roundRect(x, y, w, h, 8);
      ctx.fillStyle = isTerm ? p.termBg : (isCode ? p.codeBg : p.winBg);
      ctx.fill();
      ctx.shadowBlur = 0;
      ctx.shadowOffsetY = 0;

      // Clipped interior
      ctx.save();
      this.roundRect(x, y, w, h, 8);
      ctx.clip();

      // Headerbar
      ctx.fillStyle = isTerm ? p.termBar : p.winBar;
      ctx.fillRect(x, y, w, barH);

      // Right-aligned Adwaita close pill dot + centered title bar stub
      ctx.fillStyle = isTerm ? "rgba(255,255,255,0.22)" : p.winLineStrong;
      this.roundRect(x + w * 0.36, y + barH * 0.34, w * 0.28, barH * 0.30, 2);
      ctx.fill();
      ctx.beginPath();
      ctx.arc(x + w - 9, y + barH * 0.5, 2.7, 0, Math.PI * 2);
      ctx.fillStyle = isTerm ? "rgba(255,255,255,0.30)" : p.winLineStrong;
      ctx.fill();

      const bodyY = y + barH;
      const bodyH = Math.max(0, h - barH);

      if (isCode) {
        // Sidebar + syntax-highlighted editor lines
        const sideW = w * 0.24;
        ctx.fillStyle = p.codeSide;
        ctx.fillRect(x, bodyY, sideW, bodyH);
        for (let i = 0; i < 4; i++) {
          ctx.fillStyle = i === 1 ? accentColor : p.winLine;
          this.roundRect(x + 6, bodyY + 8 + i * 9, sideW - 12, 3.2, 1.6);
          ctx.fill();
        }
        const ex = x + sideW + 9;
        const ew = Math.max(10, w - sideW - 18);
        const lineColors = [accentColor, p.accent2, p.winLineStrong, p.accent3, p.winLine, accentColor];
        for (let i = 0; i < 6; i++) {
          const ly = bodyY + 9 + i * 9.5;
          if (ly + 4 > y + h - 5) break;
          const indent = (i % 3 === 1 ? 10 : i % 3 === 2 ? 18 : 0);
          ctx.fillStyle = lineColors[i % lineColors.length];
          ctx.globalAlpha = alpha * (i % 2 === 0 ? 0.78 : 0.45);
          this.roundRect(ex + indent, ly, Math.max(12, ew * (0.35 + ((i * 29) % 50) / 100) - indent), 3.4, 1.7);
          ctx.fill();
        }
        ctx.globalAlpha = alpha;
      } else if (isTerm) {
        // Terminal green prompt + command lines
        const lines = [
          { c: "#2ec27e", w: 0.22, c2: "rgba(255,255,255,0.55)", w2: 0.42 },
          { c: "#78aeed", w: 0.56 },
          { c: "rgba(255,255,255,0.34)", w: 0.68 },
          { c: "#2ec27e", w: 0.22, c2: "#f5c211", w2: 0.30 },
          { c: "rgba(255,255,255,0.28)", w: 0.48 }
        ];
        lines.forEach((ln, idx) => {
          const ly = bodyY + 10 + idx * 10;
          if (ly + 4 > y + h - 6) return;
          ctx.fillStyle = ln.c;
          this.roundRect(x + 9, ly, (w - 18) * ln.w, 3.5, 1.7);
          ctx.fill();
          if (ln.c2) {
            ctx.fillStyle = ln.c2;
            this.roundRect(x + 13 + (w - 18) * ln.w, ly, (w - 18) * ln.w2, 3.5, 1.7);
            ctx.fill();
          }
        });
      } else if (isBrowser) {
        // Browser hero banner + two cards
        ctx.fillStyle = accentColor;
        ctx.globalAlpha = alpha * 0.24;
        this.roundRect(x + 9, bodyY + 8, w - 18, Math.max(12, bodyH * 0.34), 5);
        ctx.fill();
        ctx.globalAlpha = alpha;

        const cy = bodyY + 14 + Math.max(12, bodyH * 0.34);
        const cardW = (w - 24) / 2;
        const cardH = Math.max(8, y + h - cy - 9);
        if (cardH > 10) {
          ctx.fillStyle = p.winSurface;
          this.roundRect(x + 9, cy, cardW, cardH, 4);
          ctx.fill();
          this.roundRect(x + 15 + cardW, cy, cardW, cardH, 4);
          ctx.fill();
        }
      } else {
        // Media / Files clean layout
        const thumbSz = Math.min(bodyH * 0.56, w * 0.34);
        ctx.fillStyle = accentColor;
        ctx.globalAlpha = alpha * 0.85;
        this.roundRect(x + 10, bodyY + 10, thumbSz, thumbSz, 6);
        ctx.fill();
        ctx.globalAlpha = alpha;
        const tx = x + 16 + thumbSz;
        const tw = Math.max(10, w - thumbSz - 26);
        ctx.fillStyle = p.winLineStrong;
        this.roundRect(tx, bodyY + 14, tw * 0.78, 4.5, 2);
        ctx.fill();
        ctx.fillStyle = p.winLine;
        this.roundRect(tx, bodyY + 24, tw * 0.54, 3.5, 1.7);
        ctx.fill();
        if (bodyH > thumbSz + 20) {
          ctx.fillStyle = accentColor;
          ctx.globalAlpha = alpha * 0.35;
          this.roundRect(x + 10, bodyY + thumbSz + 18, w - 20, 4, 2);
          ctx.fill();
          ctx.globalAlpha = alpha;
        }
      }

      ctx.restore();

      // Hairline border (highlighted slightly when hover HUD is active)
      this.roundRect(x, y, w, h, 8);
      ctx.strokeStyle = showHoverHud > 0.1 ? p.accent : p.winBorder;
      ctx.lineWidth = showHoverHud > 0.1 ? 1.5 : 1;
      ctx.stroke();

      // Overview L5 Hover Chrome (app icon badge + caption pill + close circle)
      if (showHoverHud > 0.05) {
        ctx.save();
        ctx.globalAlpha = alpha * showHoverHud;
        // Top-right close button
        const cr = 7;
        ctx.beginPath();
        ctx.arc(x + w - 2, y + 2, cr, 0, Math.PI * 2);
        ctx.fillStyle = "#36363c";
        ctx.fill();
        ctx.strokeStyle = "rgba(255,255,255,0.22)";
        ctx.lineWidth = 1;
        ctx.stroke();
        ctx.strokeStyle = "#ffffff";
        ctx.lineWidth = 1.3;
        ctx.beginPath();
        ctx.moveTo(x + w - 4.4, y - 0.4);
        ctx.lineTo(x + w + 0.4, y + 4.4);
        ctx.moveTo(x + w + 0.4, y - 0.4);
        ctx.lineTo(x + w - 4.4, y + 4.4);
        ctx.stroke();

        // Bottom centered icon badge + caption pill
        const badgeSz = 16;
        const bx = x + w / 2 - badgeSz / 2;
        const by = y + h - badgeSz * 0.55;
        this.roundRect(bx, by, badgeSz, badgeSz, 4.5);
        ctx.fillStyle = accentColor;
        ctx.fill();
        ctx.strokeStyle = "rgba(255,255,255,0.35)";
        ctx.lineWidth = 0.8;
        ctx.stroke();
        ctx.restore();
      }

      ctx.restore();
    }

    drawQuickSettingsPopover(sx, sy, sw, tbH, p, amt) {
      if (amt <= 0.02) return;
      const ctx = this.ctx;
      const pw = Math.min(sw * 0.48, 174);
      const ph = Math.min(sw * 0.40, 146);
      const px = sx + sw - pw - 8;
      const py = sy + tbH + 6 + (1 - amt) * -6;

      ctx.save();
      ctx.globalAlpha = amt;
      ctx.shadowColor = p.shadow;
      ctx.shadowBlur = 22;
      ctx.shadowOffsetY = 8;
      this.roundRect(px, py, pw, ph, 13);
      ctx.fillStyle = p.popoverBg;
      ctx.fill();
      ctx.shadowBlur = 0;
      ctx.shadowOffsetY = 0;
      ctx.strokeStyle = p.popoverBorder;
      ctx.lineWidth = 1;
      ctx.stroke();

      // Row 0: Battery pill + Settings/Power circular buttons
      const pad = 10;
      const r0y = py + pad;
      this.roundRect(px + pad, r0y, 38, 14, 7);
      ctx.fillStyle = p.popoverCard;
      ctx.fill();
      ctx.fillStyle = p.accent2;
      this.roundRect(px + pad + 4, r0y + 4, 10, 6, 1.5);
      ctx.fill();
      for (let i = 0; i < 3; i++) {
        ctx.beginPath();
        ctx.arc(px + pw - pad - 7 - i * 18, r0y + 7, 6.5, 0, Math.PI * 2);
        ctx.fillStyle = p.popoverCard;
        ctx.fill();
      }

      // Row 1 & 2: Volume + Brightness sliders
      const drawSlider = (syPos, fillRatio, color) => {
        const trackX = px + pad + 14;
        const trackW = pw - pad * 2 - 14;
        ctx.beginPath();
        ctx.arc(px + pad + 5, syPos + 3, 3.5, 0, Math.PI * 2);
        ctx.fillStyle = p.popoverSub;
        ctx.fill();
        this.roundRect(trackX, syPos + 1.5, trackW, 3.5, 2);
        ctx.fillStyle = p.popoverCard;
        ctx.fill();
        this.roundRect(trackX, syPos + 1.5, trackW * fillRatio, 3.5, 2);
        ctx.fillStyle = color;
        ctx.fill();
        ctx.beginPath();
        ctx.arc(trackX + trackW * fillRatio, syPos + 3.2, 4.5, 0, Math.PI * 2);
        ctx.fillStyle = "#ffffff";
        ctx.fill();
      };
      drawSlider(r0y + 24, 0.72, p.accent);
      drawSlider(r0y + 40, 0.84, p.accent);

      // 2x2 Quick Toggle pills (Wi-Fi active, Bluetooth active, Dark Style, Rotate)
      const gridY = r0y + 56;
      const gap = 6;
      const pillW = (pw - pad * 2 - gap) / 2;
      const pillH = 22;
      const pills = [
        { active: true, label: "Wi-Fi" },
        { active: true, label: "BT" },
        { active: !p.isLight, label: this.lang === "zh" ? "深色" : "Dark" },
        { active: false, label: this.lang === "zh" ? "旋转" : "Rotate" }
      ];
      pills.forEach((item, idx) => {
        const col = idx % 2;
        const row = Math.floor(idx / 2);
        const bx = px + pad + col * (pillW + gap);
        const by = gridY + row * (pillH + gap);
        this.roundRect(bx, by, pillW, pillH, 11);
        ctx.fillStyle = item.active ? (p.accentPill || p.accent) : p.popoverCard;
        ctx.fill();

        ctx.beginPath();
        ctx.arc(bx + 11, by + pillH / 2, 3.5, 0, Math.PI * 2);
        ctx.fillStyle = item.active ? "#ffffff" : p.popoverSub;
        ctx.fill();

        ctx.fillStyle = item.active ? "#ffffff" : p.popoverText;
        ctx.font = '600 8px "Segoe UI", "PingFang SC", sans-serif';
        ctx.fillText(item.label, bx + 19, by + pillH / 2 + 2.8);
      });

      ctx.restore();
    }

    drawDateMenuPopover(sx, sy, sw, tbH, p, amt) {
      if (amt <= 0.02) return;
      const ctx = this.ctx;
      const pw = Math.min(sw * 0.58, 206);
      const ph = Math.min(sw * 0.36, 132);
      const px = sx + (sw - pw) / 2;
      const py = sy + tbH + 6 + (1 - amt) * -6;

      ctx.save();
      ctx.globalAlpha = amt;
      ctx.shadowColor = p.shadow;
      ctx.shadowBlur = 22;
      ctx.shadowOffsetY = 8;
      this.roundRect(px, py, pw, ph, 13);
      ctx.fillStyle = p.popoverBg;
      ctx.fill();
      ctx.shadowBlur = 0;
      ctx.shadowOffsetY = 0;
      ctx.strokeStyle = p.popoverBorder;
      ctx.lineWidth = 1;
      ctx.stroke();

      const pad = 9;
      const leftW = (pw - pad * 3) * 0.54;
      const rightX = px + pad * 2 + leftW;
      const rightW = pw - pad * 3 - leftW;

      // Left column: SMTC Media card + Notification card
      this.roundRect(px + pad, py + pad, leftW, 44, 8);
      ctx.fillStyle = p.popoverCard;
      ctx.fill();
      this.roundRect(px + pad + 6, py + pad + 7, 28, 28, 5);
      ctx.fillStyle = p.accent4;
      ctx.fill();
      ctx.fillStyle = p.popoverText;
      this.roundRect(px + pad + 40, py + pad + 11, leftW - 48, 4, 2);
      ctx.fill();
      ctx.fillStyle = p.popoverSub;
      this.roundRect(px + pad + 40, py + pad + 20, (leftW - 48) * 0.65, 3, 1.5);
      ctx.fill();
      // Play / Next dots
      for (let i = 0; i < 3; i++) {
        ctx.beginPath();
        ctx.arc(px + pad + 44 + i * 11, py + pad + 32, 2.2, 0, Math.PI * 2);
        ctx.fillStyle = i === 1 ? p.accent : p.popoverSub;
        ctx.fill();
      }

      // Notification card
      const ny = py + pad + 51;
      this.roundRect(px + pad, ny, leftW, ph - pad * 2 - 51, 8);
      ctx.fillStyle = p.popoverCard;
      ctx.fill();
      ctx.beginPath();
      ctx.arc(px + pad + 11, ny + 13, 4.5, 0, Math.PI * 2);
      ctx.fillStyle = p.accent2;
      ctx.fill();
      ctx.fillStyle = p.popoverText;
      this.roundRect(px + pad + 20, ny + 10, leftW - 28, 3.8, 1.8);
      ctx.fill();
      ctx.fillStyle = p.popoverSub;
      this.roundRect(px + pad + 20, ny + 19, (leftW - 28) * 0.78, 3, 1.5);
      ctx.fill();

      // Right column: Compact GNOME Calendar
      ctx.fillStyle = p.popoverText;
      ctx.font = '700 9px "Segoe UI", "PingFang SC", sans-serif';
      ctx.fillText(this.lang === "zh" ? "12月 28" : "Dec 28", rightX + 2, py + pad + 12);

      const calY = py + pad + 24;
      const cellW = rightW / 7;
      const cellH = 14;
      for (let r = 0; r < 5; r++) {
        for (let c = 0; c < 7; c++) {
          const cx = rightX + c * cellW + cellW / 2;
          const cy = calY + r * cellH + cellH / 2;
          const isToday = r === 2 && c === 4;
          if (isToday) {
            ctx.beginPath();
            ctx.arc(cx, cy, 5.2, 0, Math.PI * 2);
            ctx.fillStyle = p.accent;
            ctx.fill();
          } else {
            ctx.beginPath();
            ctx.arc(cx, cy, 1.8, 0, Math.PI * 2);
            ctx.fillStyle = p.popoverSub;
            ctx.globalAlpha = amt * (r === 0 ? 0.35 : 0.6);
            ctx.fill();
            ctx.globalAlpha = amt;
          }
        }
      }

      ctx.restore();
    }

    drawDashIcon(ix, iy, sz, idx, p, alpha) {
      const ctx = this.ctx;
      ctx.save();
      ctx.globalAlpha = alpha;
      const bgColors = [p.hig[0], p.hig[1], "#242428", p.hig[5], p.hig[3], "transparent"];
      const isShowApps = idx === 5;
      if (!isShowApps) {
        this.roundRect(ix, iy, sz, sz, 4.5);
        ctx.fillStyle = bgColors[idx];
        ctx.fill();
        // Distinct crisp inner glyph per icon
        ctx.fillStyle = "rgba(255,255,255,0.88)";
        if (idx === 0) {
          // Files folder glyph
          this.roundRect(ix + sz * 0.22, iy + sz * 0.32, sz * 0.56, sz * 0.42, 1.8);
          ctx.fill();
        } else if (idx === 1) {
          // Browser globe circle
          ctx.beginPath();
          ctx.arc(ix + sz / 2, iy + sz / 2, sz * 0.26, 0, Math.PI * 2);
          ctx.fill();
        } else if (idx === 2) {
          // Terminal prompt bar
          this.roundRect(ix + sz * 0.22, iy + sz * 0.36, sz * 0.26, sz * 0.14, 1);
          ctx.fill();
          ctx.fillStyle = "#2ec27e";
          this.roundRect(ix + sz * 0.52, iy + sz * 0.54, sz * 0.26, sz * 0.12, 1);
          ctx.fill();
        } else if (idx === 3) {
          // Code brackets
          this.roundRect(ix + sz * 0.24, iy + sz * 0.28, sz * 0.52, sz * 0.12, 1);
          ctx.fill();
          this.roundRect(ix + sz * 0.34, iy + sz * 0.52, sz * 0.42, sz * 0.12, 1);
          ctx.fill();
        } else {
          // Media / Settings ring
          ctx.beginPath();
          ctx.arc(ix + sz / 2, iy + sz / 2, sz * 0.22, 0, Math.PI * 2);
          ctx.fill();
        }
        // Running dot indicator under active apps
        if (idx < 3) {
          ctx.beginPath();
          ctx.arc(ix + sz / 2, iy + sz + 3.2, 1.4, 0, Math.PI * 2);
          ctx.fillStyle = "#ffffff";
          ctx.fill();
        }
      } else {
        // Authentic 3x3 GNOME Show Apps dot grid
        const dotR = 1.45;
        const step = sz * 0.28;
        const ox = ix + sz / 2 - step;
        const oy = iy + sz / 2 - step;
        ctx.fillStyle = "#ffffff";
        for (let r = 0; r < 3; r++) {
          for (let c = 0; c < 3; c++) {
            ctx.beginPath();
            ctx.arc(ox + c * step, oy + r * step, dotR, 0, Math.PI * 2);
            ctx.fill();
          }
        }
      }
      ctx.restore();
    }

    drawMonitor(cfg) {
      const ctx = this.ctx;
      const {
        x, y, w, h, p, label, primaryBadge, isSecondary,
        overviewAmt, wsShift, appGridAmt, hoverHudAmt,
        peekAmt, peekWindows, peekHighlight,
        quickSettingsAmt, dateMenuAmt,
        windows, draggedOutAmt, draggedInAmt
      } = cfg;

      ctx.save();

      // Subtle desk shadow & monitor bezel
      ctx.shadowColor = p.shadow;
      ctx.shadowBlur = 34;
      ctx.shadowOffsetY = 14;
      this.roundRect(x, y, w, h, 15);
      ctx.fillStyle = p.bezelFrame;
      ctx.fill();
      ctx.shadowBlur = 0;
      ctx.shadowOffsetY = 0;

      ctx.strokeStyle = p.bezelBorder;
      ctx.lineWidth = 1.25;
      ctx.stroke();

      // Minimal monitor stand hint
      const standW = w * 0.18;
      this.roundRect(x + (w - standW) / 2, y + h + 3, standW, 3.5, 2);
      ctx.fillStyle = p.stand;
      ctx.fill();

      // Monitor caption above bezel
      ctx.font = '600 11px "Segoe UI Variable", "Segoe UI", "PingFang SC", sans-serif';
      ctx.fillStyle = p.label;
      ctx.fillText(label, x + 6, y - 10);

      if (primaryBadge > 0.05) {
        ctx.save();
        ctx.globalAlpha = primaryBadge;
        const badgeText = this.lang === "zh" ? "Shell 主屏" : "Shell Primary";
        const bw = this.lang === "zh" ? 70 : 82;
        const bh = 18;
        const bx = x + w - bw - 4;
        const by = y - 22;
        this.roundRect(bx, by, bw, bh, 9);
        ctx.fillStyle = p.accent;
        ctx.fill();
        ctx.fillStyle = "#ffffff";
        ctx.font = '600 10px "Segoe UI", "PingFang SC", sans-serif';
        ctx.textAlign = "center";
        ctx.fillText(badgeText, bx + bw / 2, by + 12.5);
        ctx.textAlign = "left";
        ctx.restore();
      }

      // Inner display clip
      const pad = 6;
      const sx = x + pad;
      const sy = y + pad;
      const sw = w - pad * 2;
      const sh = h - pad * 2;
      this.roundRect(sx, sy, sw, sh, 10);
      ctx.clip();

      // Overview neutral backdrop (#222226)
      ctx.fillStyle = p.shellBg;
      ctx.fillRect(sx, sy, sw, sh);

      // Top bar (blends cleanly #000000 <-> #222226 in Overview!)
      const tbH = 19;
      ctx.fillStyle = overviewAmt > 0.5 ? p.topBarOv : p.topBar;
      ctx.fillRect(sx, sy, sw, tbH);

      // Left: Morphing Activities Workspace Pill (WorkspaceDot!)
      const pillX = sx + 10;
      const dot1W = lerp(16, 6, wsShift);
      const dot2W = lerp(6, 16, wsShift);
      ctx.fillStyle = p.topBarText;
      ctx.globalAlpha = lerp(0.92, 0.42, wsShift);
      this.roundRect(pillX, sy + 7, dot1W, 5, 2.5);
      ctx.fill();
      ctx.globalAlpha = lerp(0.42, 0.92, wsShift);
      this.roundRect(pillX + dot1W + 4, sy + 7, dot2W, 5, 2.5);
      ctx.fill();
      ctx.globalAlpha = 1;

      // Center: Date & Clock (highlighted pill when DateMenu is open)
      if (dateMenuAmt > 0.05) {
        ctx.save();
        ctx.globalAlpha = dateMenuAmt * 0.22;
        this.roundRect(sx + sw / 2 - 36, sy + 2.5, 72, 14, 7);
        ctx.fillStyle = "#ffffff";
        ctx.fill();
        ctx.restore();
      }
      ctx.fillStyle = p.topBarText;
      ctx.font = '600 9.5px "Segoe UI", "PingFang SC", sans-serif';
      ctx.textAlign = "center";
      ctx.fillText(this.lang === "zh" ? "12月28日 00:24" : "Dec 28 00:24", sx + sw / 2, sy + 12.8);
      ctx.textAlign = "left";

      // Right: Tray + Quick Settings pill (highlighted when QS is open)
      if (quickSettingsAmt > 0.05) {
        ctx.save();
        ctx.globalAlpha = quickSettingsAmt * 0.22;
        this.roundRect(sx + sw - 42, sy + 2.5, 36, 14, 7);
        ctx.fillStyle = "#ffffff";
        ctx.fill();
        ctx.restore();
      }
      ctx.fillStyle = p.topBarText;
      ctx.globalAlpha = 0.78;
      ctx.beginPath();
      ctx.arc(sx + sw - 33, sy + 9.5, 2.2, 0, Math.PI * 2);
      ctx.fill();
      this.roundRect(sx + sw - 26, sy + 7, 7, 5, 2);
      ctx.fill();
      this.roundRect(sx + sw - 16, sy + 7, 10, 5, 2);
      ctx.fill();
      ctx.globalAlpha = 1;

      // Overview Search Entry Pill (reflects Remote Monitor Peek title when peeking!)
      if (overviewAmt > 0.04) {
        ctx.save();
        ctx.globalAlpha = overviewAmt;
        const isPeeking = peekAmt > 0.25;
        const searchW = Math.min(sw * (isPeeking ? 0.48 : 0.36), isPeeking ? 168 : 126);
        const searchH = 16;
        const searchX = sx + (sw - searchW) / 2;
        const searchY = lerp(sy + tbH - 10, sy + tbH + 7, overviewAmt);
        this.roundRect(searchX, searchY, searchW, searchH, 8);
        ctx.fillStyle = isPeeking ? p.accentSoft : p.searchBg;
        ctx.fill();
        ctx.strokeStyle = isPeeking ? p.accent : p.searchBorder;
        ctx.lineWidth = isPeeking ? 1.0 : 0.8;
        ctx.stroke();
        // Magnifier circle + placeholder label
        ctx.strokeStyle = isPeeking ? "#ffffff" : "rgba(255,255,255,0.62)";
        ctx.lineWidth = 1.1;
        ctx.beginPath();
        ctx.arc(searchX + 10, searchY + 7.5, 2.6, 0, Math.PI * 2);
        ctx.stroke();
        ctx.fillStyle = isPeeking ? "#ffffff" : "rgba(255,255,255,0.58)";
        ctx.font = '500 8px "Segoe UI", "PingFang SC", sans-serif';
        const searchText = isPeeking
          ? (this.lang === "zh" ? "预览中 · 显示器 2" : "Peeking · Display 2")
          : (this.lang === "zh" ? "键入以搜索..." : "Type to search...");
        ctx.fillText(searchText, searchX + 17, searchY + 10.7);
        ctx.restore();
      }

      // Workspace Thumbnails Strip (fades out cleanly as App Grid expands)
      const thumbsVis = overviewAmt * clamp(1 - appGridAmt * 1.65, 0, 1);
      if (thumbsVis > 0.02) {
        ctx.save();
        ctx.globalAlpha = thumbsVis;
        const thumbW = 48;
        const thumbH = 26;
        const tGap = 9;
        const totalW = thumbW * 2 + tGap;
        const startX = sx + (sw - totalW) / 2;
        const stripY = sy + tbH + 28 + appGridAmt * 10;

        for (let i = 0; i < 2; i++) {
          const tx = startX + i * (thumbW + tGap);
          ctx.save();
          this.roundRect(tx, stripY, thumbW, thumbH, 5);
          ctx.clip();
          const wall = this.getWallpaperCanvas((isSecondary ? 1 - i : i));
          ctx.drawImage(wall, tx, stripY, thumbW, thumbH);
          // Miniature window blocks inside thumbnail
          ctx.fillStyle = "rgba(255,255,255,0.82)";
          this.roundRect(tx + 5, stripY + 6, 17, 13, 2);
          ctx.fill();
          ctx.fillStyle = "rgba(30,30,36,0.75)";
          this.roundRect(tx + 25, stripY + 8, 17, 11, 2);
          ctx.fill();
          ctx.restore();
        }

        // Active rounded focus ring sliding smoothly with wsShift
        const activeTx = startX + wsShift * (thumbW + tGap);
        this.roundRect(activeTx - 1.5, stripY - 1.5, thumbW + 3, thumbH + 3, 6.5);
        ctx.strokeStyle = "#ffffff";
        ctx.lineWidth = 1.7;
        ctx.stroke();
        ctx.restore();
      }

      // Main Workspace Cards (with DComp-style soft outer shadow + 0.94x inactive scale!)
      const deskTop = sy + tbH;
      const deskH = sh - tbH;
      const wsScale = lerp(1.0, lerp(0.61, 0.26, appGridAmt), overviewAmt);
      const wsW = sw * wsScale;
      const wsH = deskH * wsScale;
      const wsCenterY = lerp(
        deskTop + deskH / 2,
        lerp(sy + tbH + 62 + wsH / 2, sy + tbH + 30 + wsH / 2, appGridAmt),
        overviewAmt
      );
      const wsGap = lerp(16, 10, appGridAmt);
      // Clip workspace viewport band when vertical Remote Peek slides cards in/out
      const peekBandTop = sy + tbH + 54;
      const peekBandBot = sy + sh - 38;
      const peekSlideSpan = wsH + 22;

      ctx.save();
      if (peekAmt > 0.01) {
        ctx.beginPath();
        ctx.rect(sx, peekBandTop, sw, Math.max(20, peekBandBot - peekBandTop));
        ctx.clip();
      }

      for (let wsIdx = 0; wsIdx < 2; wsIdx++) {
        const offsetUnits = wsIdx - wsShift;
        const inactiveFrac = clamp(Math.abs(offsetUnits), 0, 1);
        const cardScale = lerp(1.0, 0.94, inactiveFrac * overviewAmt);
        const cw = wsW * cardScale;
        const ch = wsH * cardScale;
        const cx = sx + sw / 2 + offsetUnits * (wsW + wsGap);
        const wx = cx - cw / 2;
        const wy = wsCenterY - ch / 2 - peekAmt * peekSlideSpan;
        const radius = lerp(0, lerp(11, 7, appGridAmt), overviewAmt);

        if (wx + cw < sx - 12 || wx > sx + sw + 12) continue;

        // Continuous DComp 9-slice-style outer shadow when in Overview
        if (overviewAmt > 0.04) {
          ctx.save();
          ctx.globalAlpha = 1 - peekAmt * 0.65;
          ctx.shadowColor = p.cardShadow;
          ctx.shadowBlur = 20 * overviewAmt;
          ctx.shadowOffsetY = 7 * overviewAmt;
          this.roundRect(wx, wy, cw, ch, radius);
          ctx.fillStyle = "#111";
          ctx.fill();
          ctx.restore();
        }

        // Clipped workspace card (Adwaita geometric wallpaper + live windows)
        ctx.save();
        ctx.globalAlpha = 1 - peekAmt * 0.65;
        this.roundRect(wx, wy, cw, ch, radius);
        ctx.clip();

        const wall = this.getWallpaperCanvas(isSecondary ? 1 - wsIdx : wsIdx);
        ctx.drawImage(wall, wx, wy, cw, ch);

        const wsWins = windows[wsIdx] || [];
        wsWins.forEach((win, idx) => {
          const isDraggedSource = wsIdx === 1 && idx === 0 && draggedOutAmt > 0.01;
          const curX = wx + lerp(win.dx, win.ox, overviewAmt) * cw;
          const curY = wy + lerp(win.dy, win.oy, overviewAmt) * ch;
          const curW = lerp(win.dw, win.ow, overviewAmt) * cw;
          const curH = lerp(win.dh, win.oh, overviewAmt) * ch;
          const alpha = isDraggedSource ? 1 - draggedOutAmt : 1;
          const showHud =
            !isSecondary && wsIdx === 0 && idx === 0 ? hoverHudAmt : 0;
          this.drawMiniWindow(
            curX, curY, curW, curH, p, win.kind, win.color, alpha, showHud
          );
        });

        if (wsIdx === 1 && draggedInAmt > 0.01) {
          this.drawMiniWindow(
            wx + 0.52 * cw,
            wy + 0.17 * ch,
            0.40 * cw,
            0.60 * ch,
            p,
            "code",
            p.accent,
            draggedInAmt,
            0
          );
        }

        ctx.restore();
      }

      // Remote Monitor Peek incoming card (Display 2 workspace slides vertically into Display 1!)
      if (peekAmt > 0.01 && peekWindows && overviewAmt > 0.1) {
        const cw = wsW;
        const ch = wsH;
        const wx = sx + (sw - cw) / 2;
        const wy = wsCenterY - ch / 2 + (1 - peekAmt) * peekSlideSpan;
        const radius = lerp(0, 11, overviewAmt);

        ctx.save();
        ctx.globalAlpha = clamp(peekAmt * 1.35, 0, 1);
        ctx.shadowColor = p.cardShadow;
        ctx.shadowBlur = 22 * peekAmt;
        ctx.shadowOffsetY = 7 * peekAmt;
        this.roundRect(wx, wy, cw, ch, radius);
        ctx.fillStyle = "#111";
        ctx.fill();
        ctx.restore();

        ctx.save();
        ctx.globalAlpha = clamp(peekAmt * 1.35, 0, 1);
        this.roundRect(wx, wy, cw, ch, radius);
        ctx.clip();
        const remoteWall = this.getWallpaperCanvas(1);
        ctx.drawImage(remoteWall, wx, wy, cw, ch);

        peekWindows.forEach((win) => {
          const curX = wx + win.ox * cw;
          const curY = wy + win.oy * ch;
          const curW = win.ow * cw;
          const curH = win.oh * ch;
          this.drawMiniWindow(curX, curY, curW, curH, p, win.kind, win.color, 1, 0);
        });
        ctx.restore();

        // Subtle remote-peek accent border
        ctx.save();
        ctx.globalAlpha = peekAmt * 0.72;
        this.roundRect(wx, wy, cw, ch, radius);
        ctx.strokeStyle = p.accent2;
        ctx.lineWidth = 1.5;
        ctx.stroke();
        ctx.restore();
      }

      ctx.restore();

      // Subtle green ring on Display 2 while Display 1 is peeking its workspaces
      if (isSecondary && peekHighlight > 0.05 && overviewAmt > 0.2) {
        ctx.save();
        ctx.globalAlpha = peekHighlight * 0.7;
        const wx = sx + (sw - wsW) / 2;
        const wy = wsCenterY - wsH / 2;
        this.roundRect(wx - 2, wy - 2, wsW + 4, wsH + 4, 12.5);
        ctx.strokeStyle = p.accent2;
        ctx.lineWidth = 1.8;
        ctx.setLineDash([5, 4]);
        ctx.stroke();
        ctx.restore();
      }

      // App Grid Matrix (5x2 icons including a 2x2 Folder tile + page dots)
      if (appGridAmt > 0.02) {
        ctx.save();
        ctx.globalAlpha = appGridAmt;
        const gridTop = sy + tbH + wsH + 40;
        const cols = 5;
        const rows = 2;
        const cell = Math.min(28, sw * 0.082);
        const gapX = Math.min(18, sw * 0.048);
        const gapY = 16;
        const gW = cols * cell + (cols - 1) * gapX;
        const gx0 = sx + (sw - gW) / 2;
        const slideY = (1 - easeOutCubic(appGridAmt)) * 18;

        for (let r = 0; r < rows; r++) {
          for (let c = 0; c < cols; c++) {
            const idx = r * cols + c;
            const ix = gx0 + c * (cell + gapX);
            const iy = gridTop + r * (cell + gapY) + slideY;
            const isFolder = idx === 3;

            if (isFolder) {
              // Authentic GNOME 2x2 App Folder tile
              this.roundRect(ix, iy, cell, cell, 8);
              ctx.fillStyle = "rgba(255, 255, 255, 0.16)";
              ctx.fill();
              ctx.strokeStyle = "rgba(255, 255, 255, 0.18)";
              ctx.lineWidth = 0.8;
              ctx.stroke();
              const mini = cell * 0.30;
              const padM = cell * 0.15;
              const fColors = [p.hig[0], p.hig[1], p.hig[3], p.hig[5]];
              for (let mi = 0; mi < 4; mi++) {
                const mx = ix + padM + (mi % 2) * (mini + cell * 0.10);
                const my = iy + padM + Math.floor(mi / 2) * (mini + cell * 0.10);
                this.roundRect(mx, my, mini, mini, 2.5);
                ctx.fillStyle = fColors[mi];
                ctx.fill();
              }
            } else {
              this.roundRect(ix, iy, cell, cell, 7.5);
              ctx.fillStyle = p.hig[idx % p.hig.length];
              ctx.fill();
              ctx.fillStyle = "rgba(255,255,255,0.44)";
              this.roundRect(
                ix + cell * 0.27,
                iy + cell * 0.27,
                cell * 0.46,
                cell * 0.46,
                4
              );
              ctx.fill();
            }
            // Subtle caption stub below icon
            ctx.fillStyle = "rgba(255,255,255,0.42)";
            this.roundRect(ix + cell * 0.14, iy + cell + 4, cell * 0.72, 2.6, 1.3);
            ctx.fill();
          }
        }

        // Page indicator dots
        const dotsY = gridTop + rows * (cell + gapY) + 4 + slideY;
        for (let i = 0; i < 3; i++) {
          ctx.beginPath();
          ctx.arc(sx + sw / 2 + (i - 1) * 9, dotsY, i === 0 ? 2.5 : 1.9, 0, Math.PI * 2);
          ctx.fillStyle = i === 0 ? "#ffffff" : "rgba(255,255,255,0.34)";
          ctx.fill();
        }
        ctx.restore();
      }

      // Floating Dash Dock on BOTH monitors
      const dashH = 29;
      const dashW = Math.min(sw * 0.60, 178);
      const dashX = sx + (sw - dashW) / 2;
      const dashY = lerp(sy + sh + 14, sy + sh - dashH - 7, overviewAmt);

      if (overviewAmt > 0.02) {
        ctx.save();
        ctx.globalAlpha = overviewAmt;
        this.roundRect(dashX, dashY, dashW, dashH, 11);
        ctx.fillStyle = p.dashBg;
        ctx.fill();
        ctx.strokeStyle = p.dashBorder;
        ctx.lineWidth = 1;
        ctx.stroke();

        const icons = 6;
        const iSize = 15.5;
        const iGap = 10;
        const sepW = 7;
        const tot = icons * iSize + (icons - 1) * iGap + sepW;
        let ix = dashX + (dashW - tot) / 2;
        for (let i = 0; i < icons; i++) {
          if (i === 5) {
            // Subtle GNOME Dash separator before Show Apps
            ctx.fillStyle = "rgba(255,255,255,0.20)";
            ctx.fillRect(ix + 1, dashY + 6, 1, dashH - 12);
            ix += sepW;
          }
          this.drawDashIcon(ix, dashY + 5.5, iSize, i, p, overviewAmt);
          ix += iSize + iGap;
        }
        ctx.restore();
      }

      // Top Bar Popovers (Phase 4: System & Notifications chapter)
      if (quickSettingsAmt > 0.02) {
        this.drawQuickSettingsPopover(sx, sy, sw, tbH, p, quickSettingsAmt);
      }
      if (dateMenuAmt > 0.02) {
        this.drawDateMenuPopover(sx, sy, sw, tbH, p, dateMenuAmt);
      }

      ctx.restore();
    }

    updateHud(t) {
      if (this.hudFillEl) {
        this.hudFillEl.style.width = (clamp(t / DEMO_END_T, 0, 1) * 100).toFixed(1) + "%";
      }

      const hudEl = document.getElementById("stageHud");
      if (hudEl) hudEl.classList.toggle("hud-hidden", t >= DEMO_END_T);
      document.body.classList.toggle("mg-settled", t >= DEMO_END_T);

      if (!this.hudPhaseEl || !this.hudHintEl) return;

      const zh = this.lang === "zh";
      if (t < 0.07) {
        this.hudPhaseEl.textContent = zh ? "桌面待机" : "Desktop Idle";
        this.hudHintEl.textContent = zh ? "向下滚动体验完整壳层演示" : "Scroll to explore the shell demo";
      } else if (t < 0.19) {
        this.hudPhaseEl.textContent = zh ? "活动概览" : "Activities Overview";
        this.hudHintEl.textContent = zh ? "窗口铺开 · 顶栏搜索 · 悬浮 Dash" : "Windows fan · Instant search · Dash";
      } else if (t < 0.30) {
        this.hudPhaseEl.textContent = zh ? "多屏工作区" : "Multi-Monitor Workspaces";
        this.hudHintEl.textContent = zh ? "点击按钮实时对比三种多屏模式" : "Click mode pills to compare live";
      } else if (t < 0.40) {
        this.hudPhaseEl.textContent = zh ? "跨屏预览工作区" : "Remote Monitor Peek";
        this.hudHintEl.textContent = zh ? "Shift + 滚轮 / 双指上下滑预览他屏" : "Shift + Scroll / 2-finger vertical peek";
      } else if (t < 0.47) {
        this.hudPhaseEl.textContent = zh ? "跨屏拖拽窗口" : "Cross-Monitor Drag";
        this.hudHintEl.textContent = zh ? "拖拽或甩动缩略图至相邻屏幕" : "Drag or flick thumbnails across displays";
      } else if (t < 0.57) {
        this.hudPhaseEl.textContent = zh ? "应用网格与文件夹" : "App Grid & Folders";
        this.hudHintEl.textContent = zh ? "双击 Win · 触摸直接横滑翻页" : "Double-tap Win · Swipe directly to page";
      } else {
        this.hudPhaseEl.textContent = zh ? "控制中心与通知日历" : "Quick Settings & DateMenu";
        this.hudHintEl.textContent = zh ? "音量亮度 · 屏幕旋转 · 媒体与通知" : "Sliders · Display rotate · Media & Calendar";
      }
    }

    drawFrame() {
      const ctx = this.ctx;
      const t = this.smoothProgress;
      this.updateHud(t);

      ctx.save();
      ctx.scale(this.dpr, this.dpr);
      ctx.clearRect(0, 0, this.cw, this.ch);

      const p = this.getPalette();

      // Choreography curves aligned to Hero -> Overview -> Workspaces -> Remote Peek -> Drag -> App Grid -> System
      const enterOv = smoothstep(0.04, 0.12, t);
      const exitOv = smoothstep(0.55, 0.61, t);
      const overviewAmt = clamp(enterOv * (1 - exitOv), 0, 1);

      const hoverHudAmt =
        smoothstep(0.10, 0.14, t) * (1 - smoothstep(0.18, 0.21, t));
      const wsPhase = smoothstep(0.19, 0.29, t);
      const peekAmt = clamp(
        smoothstep(0.30, 0.34, t) * (1 - smoothstep(0.37, 0.40, t)),
        0,
        1
      );
      const dragPhase = smoothstep(0.40, 0.47, t);
      const appGridAmt = clamp(
        smoothstep(0.47, 0.51, t) * (1 - smoothstep(0.54, 0.57, t)),
        0,
        1
      );
      const popoverAmt = clamp(
        smoothstep(0.58, 0.62, t) * (1 - smoothstep(0.67, 0.70, t)),
        0,
        1
      );

      let wsShiftM1 = 0;
      let wsShiftM2 = 0;
      let badgeM1 = 0;
      let badgeM2 = 0;

      if (this.mode === "independent") {
        wsShiftM1 = wsPhase;
        wsShiftM2 = 0;
        badgeM1 = overviewAmt * 0.9;
      } else if (this.mode === "primary") {
        wsShiftM1 = 0;
        wsShiftM2 = wsPhase;
        badgeM2 = overviewAmt;
      } else {
        wsShiftM1 = wsPhase;
        wsShiftM2 = wsPhase;
        badgeM1 = overviewAmt * 0.9;
      }

      const breathY = this.reducedMotion ? 0 : Math.sin(this.time * 0.95) * 2.0;
      const gap = Math.min(26, this.cw * 0.028);
      const maxTotalW = Math.min(this.cw * 0.92, 920);
      const mW = (maxTotalW - gap) / 2;
      const mH = Math.min(mW * 0.64, this.ch * 0.58);
      const startX = (this.cw - (mW * 2 + gap)) / 2;
      const startY = (this.ch - mH) / 2 + breathY;

      const m1Windows = [
        [
          { dx: 0.05, dy: 0.07, dw: 0.60, dh: 0.78, ox: 0.05, oy: 0.14, ow: 0.43, oh: 0.68, kind: "code", color: p.accent },
          { dx: 0.38, dy: 0.20, dw: 0.55, dh: 0.70, ox: 0.52, oy: 0.18, ow: 0.42, oh: 0.62, kind: "terminal", color: p.accent2 }
        ],
        [
          { dx: 0.10, dy: 0.10, dw: 0.66, dh: 0.76, ox: 0.07, oy: 0.15, ow: 0.41, oh: 0.65, kind: "code", color: p.accent },
          { dx: 0.36, dy: 0.22, dw: 0.54, dh: 0.66, ox: 0.53, oy: 0.20, ow: 0.40, oh: 0.58, kind: "browser", color: p.accent3 }
        ]
      ];

      const m2Windows = [
        [
          { dx: 0.06, dy: 0.08, dw: 0.80, dh: 0.80, ox: 0.08, oy: 0.15, ow: 0.45, oh: 0.67, kind: "browser", color: p.accent2 },
          { dx: 0.46, dy: 0.24, dw: 0.47, dh: 0.64, ox: 0.57, oy: 0.20, ow: 0.36, oh: 0.58, kind: "media", color: p.accent4 }
        ],
        [
          { dx: 0.08, dy: 0.12, dw: 0.76, dh: 0.76, ox: 0.08, oy: 0.17, ow: 0.42, oh: 0.62, kind: "media", color: p.accent4 }
        ]
      ];

      const draggedOut = smoothstep(0.0, 0.24, dragPhase);
      const draggedIn = smoothstep(0.76, 1.0, dragPhase);

      this.drawMonitor({
        x: startX,
        y: startY,
        w: mW,
        h: mH,
        p,
        label: this.lang === "zh" ? "显示器 1 · 主屏" : "Display 1 · Primary",
        primaryBadge: badgeM1,
        isSecondary: false,
        overviewAmt,
        wsShift: wsShiftM1,
        appGridAmt,
        hoverHudAmt,
        peekAmt,
        peekWindows: m2Windows[0],
        peekHighlight: 0,
        quickSettingsAmt: popoverAmt,
        dateMenuAmt: 0,
        windows: m1Windows,
        draggedOutAmt: draggedOut,
        draggedInAmt: 0
      });

      this.drawMonitor({
        x: startX + mW + gap,
        y: startY,
        w: mW,
        h: mH,
        p,
        label: this.lang === "zh" ? "显示器 2 · 副屏" : "Display 2 · Secondary",
        primaryBadge: badgeM2,
        isSecondary: true,
        overviewAmt,
        wsShift: wsShiftM2,
        appGridAmt: appGridAmt * 0.22,
        hoverHudAmt: 0,
        peekAmt: 0,
        peekWindows: null,
        peekHighlight: peekAmt,
        quickSettingsAmt: 0,
        dateMenuAmt: popoverAmt,
        windows: m2Windows,
        draggedOutAmt: 0,
        draggedInAmt: draggedIn
      });

      // Subtle dashed bridge linking Display 2 -> Display 1 during Remote Peek
      if (peekAmt > 0.08 && overviewAmt > 0.3) {
        ctx.save();
        ctx.strokeStyle = p.accent2;
        ctx.globalAlpha = 0.42 * peekAmt;
        ctx.lineWidth = 1.8;
        ctx.setLineDash([4, 4]);
        const rx = startX + mW + gap + mW * 0.22;
        const lx = startX + mW * 0.78;
        const midY = startY + mH * 0.50;
        ctx.beginPath();
        ctx.moveTo(rx, midY);
        ctx.quadraticCurveTo(startX + mW + gap / 2, midY - 26, lx, midY);
        ctx.stroke();
        ctx.restore();
      }

      // Flying Cross-Monitor DWM Drag Ghost with subtle motion trail
      if (dragPhase > 0.04 && dragPhase < 0.96 && overviewAmt > 0.3) {
        const arc = Math.sin(dragPhase * Math.PI);
        const fx = lerp(startX + mW * 0.33, startX + mW + gap + mW * 0.62, dragPhase);
        const fy = lerp(startY + mH * 0.52, startY + mH * 0.50, dragPhase) - arc * 40;
        const fw = mW * 0.27 * (1 + arc * 0.08);
        const fh = mH * 0.32 * (1 + arc * 0.08);

        // Soft glowing arc path
        ctx.save();
        ctx.strokeStyle = p.accent;
        ctx.globalAlpha = 0.28 * arc;
        ctx.lineWidth = 2;
        ctx.setLineDash([4, 5]);
        ctx.beginPath();
        ctx.moveTo(startX + mW * 0.33, startY + mH * 0.52);
        ctx.quadraticCurveTo(
          startX + mW + gap / 2,
          startY + mH * 0.50 - 76,
          startX + mW + gap + mW * 0.62,
          startY + mH * 0.50
        );
        ctx.stroke();
        ctx.restore();

        ctx.save();
        ctx.translate(fx, fy);
        ctx.rotate((0.5 - dragPhase) * -0.08 * arc);
        this.drawMiniWindow(-fw / 2, -fh / 2, fw, fh, p, "code", p.accent, 0.96, 0);
        ctx.restore();
      }

      ctx.restore();
    }
  }

  window.WinomeOverviewBackdrop = WinomeOverviewBackdrop;
})();
