// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Pure, UTF-8-safe top-bar clock & custom date formatter shared by shell-panel,
// winome-settings live preview, and unit tests.

#pragma once

#include <cstdio>
#include <cstring>
#include <string>

namespace winome {

struct ClockDateTimeParts {
  int year = 2026;
  int month = 1;       // 1..12
  int day = 1;         // 1..31
  int weekday = 1;     // 1=Mon..7=Sun (matches g_date_time_get_day_of_week)
  int hour24 = 0;      // 0..23
  int minute = 0;      // 0..59
  int second = 0;      // 0..59
};

// Strip control characters and clamp length so malformed config values never
// break top-bar layout or rendering.
inline std::string sanitize_clock_date_format(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (unsigned char ch : raw) {
    if (ch < 0x20 || ch == 0x7F)
      continue;
    out.push_back(static_cast<char>(ch));
    if (out.size() >= 64)
      break;
  }
  while (!out.empty() && out.front() == ' ')
    out.erase(out.begin());
  while (!out.empty() && out.back() == ' ')
    out.pop_back();
  return out;
}

inline bool clock_date_format_has_time_tokens(const std::string& fmt) {
  for (size_t i = 0; i < fmt.size(); ++i) {
    if (fmt[i] == '%' && i + 1 < fmt.size()) {
      const char n = fmt[i + 1];
      if (n == 'H' || n == 'I' || n == 'k' || n == 'l' ||
          n == 'M' || n == 'S' || n == 'T' || n == 'R' || n == 'r') {
        return true;
      }
      ++i;
      continue;
    }
    if (fmt.compare(i, 2, "HH") == 0 || fmt.compare(i, 2, "hh") == 0 ||
        fmt.compare(i, 2, "mm") == 0 || fmt.compare(i, 2, "ss") == 0) {
      return true;
    }
  }
  return false;
}

inline bool clock_date_format_has_seconds(const std::string& fmt) {
  for (size_t i = 0; i < fmt.size(); ++i) {
    if (fmt[i] == '%' && i + 1 < fmt.size()) {
      const char n = fmt[i + 1];
      if (n == 'S' || n == 'T' || n == 'r')
        return true;
      ++i;
      continue;
    }
    if (fmt.compare(i, 2, "ss") == 0)
      return true;
  }
  return false;
}

inline std::string expand_custom_clock_format(const std::string& raw_fmt,
                                              const ClockDateTimeParts& dt,
                                              bool zh) {
  static const char* const kEnMonShort[12] = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  static const char* const kEnMonLong[12] = {
      "January", "February", "March", "April", "May", "June",
      "July", "August", "September", "October", "November", "December"};
  static const char* const kEnWdShort[7] = {
      "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
  static const char* const kEnWdLong[7] = {
      "Monday", "Tuesday", "Wednesday", "Thursday",
      "Friday", "Saturday", "Sunday"};
  static const char* const kZhWdShort[7] = {
      "\xE5\x91\xA8\xE4\xB8\x80", "\xE5\x91\xA8\xE4\xBA\x8C",
      "\xE5\x91\xA8\xE4\xB8\x89", "\xE5\x91\xA8\xE5\x9B\x9B",
      "\xE5\x91\xA8\xE4\xBA\x94", "\xE5\x91\xA8\xE5\x85\xAD",
      "\xE5\x91\xA8\xE6\x97\xA5"};
  static const char* const kZhWdLong[7] = {
      "\xE6\x98\x9F\xE6\x9C\x9F\xE4\xB8\x80",
      "\xE6\x98\x9F\xE6\x9C\x9F\xE4\xBA\x8C",
      "\xE6\x98\x9F\xE6\x9C\x9F\xE4\xB8\x89",
      "\xE6\x98\x9F\xE6\x9C\x9F\xE5\x9B\x9B",
      "\xE6\x98\x9F\xE6\x9C\x9F\xE4\xBA\x94",
      "\xE6\x98\x9F\xE6\x9C\x9F\xE5\x85\xAD",
      "\xE6\x98\x9F\xE6\x9C\x9F\xE6\x97\xA5"};

  const int mon = (dt.month >= 1 && dt.month <= 12) ? dt.month : 1;
  const int day = (dt.day >= 1 && dt.day <= 31) ? dt.day : 1;
  const int dow = (dt.weekday >= 1 && dt.weekday <= 7) ? dt.weekday : 1;
  const int h24 = (dt.hour24 >= 0 && dt.hour24 <= 23) ? dt.hour24 : 0;
  const int h12 = (h24 % 12 == 0) ? 12 : (h24 % 12);
  const int min = (dt.minute >= 0 && dt.minute <= 59) ? dt.minute : 0;
  const int sec = (dt.second >= 0 && dt.second <= 59) ? dt.second : 0;
  const char* ampm = (h24 < 12) ? (zh ? "\xE4\xB8\x8A\xE5\x8D\x88" : "AM")
                                : (zh ? "\xE4\xB8\x8B\xE5\x8D\x88" : "PM");

  const std::string fmt = sanitize_clock_date_format(raw_fmt);
  std::string out;
  out.reserve(fmt.size() + 32);
  char buf[32];

  auto is_ascii_alpha = [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
  };

  for (size_t i = 0; i < fmt.size();) {
    if (fmt[i] == '%' && i + 1 < fmt.size()) {
      const char code = fmt[i + 1];
      i += 2;
      switch (code) {
        case '%': out.push_back('%'); break;
        case 'Y': std::snprintf(buf, sizeof(buf), "%04d", dt.year); out += buf; break;
        case 'y': std::snprintf(buf, sizeof(buf), "%02d", dt.year % 100); out += buf; break;
        case 'm': std::snprintf(buf, sizeof(buf), "%02d", mon); out += buf; break;
        case 'd': std::snprintf(buf, sizeof(buf), "%02d", day); out += buf; break;
        case 'e': std::snprintf(buf, sizeof(buf), "%d", day); out += buf; break;
        case 'a': out += zh ? kZhWdShort[dow - 1] : kEnWdShort[dow - 1]; break;
        case 'A': out += zh ? kZhWdLong[dow - 1] : kEnWdLong[dow - 1]; break;
        case 'b':
          if (zh) {
            std::snprintf(buf, sizeof(buf), "%d\xE6\x9C\x88", mon);
            out += buf;
          } else {
            out += kEnMonShort[mon - 1];
          }
          break;
        case 'B':
          if (zh) {
            std::snprintf(buf, sizeof(buf), "%d\xE6\x9C\x88", mon);
            out += buf;
          } else {
            out += kEnMonLong[mon - 1];
          }
          break;
        case 'H': std::snprintf(buf, sizeof(buf), "%02d", h24); out += buf; break;
        case 'k': std::snprintf(buf, sizeof(buf), "%d", h24); out += buf; break;
        case 'I': std::snprintf(buf, sizeof(buf), "%02d", h12); out += buf; break;
        case 'l': std::snprintf(buf, sizeof(buf), "%d", h12); out += buf; break;
        case 'M': std::snprintf(buf, sizeof(buf), "%02d", min); out += buf; break;
        case 'S': std::snprintf(buf, sizeof(buf), "%02d", sec); out += buf; break;
        case 'p': out += ampm; break;
        case 'R': std::snprintf(buf, sizeof(buf), "%02d:%02d", h24, min); out += buf; break;
        case 'T': std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h24, min, sec); out += buf; break;
        default:
          out.push_back('%');
          out.push_back(code);
          break;
      }
      continue;
    }

    // Human-friendly date/time tokens (longest match first).
    if (fmt.compare(i, 4, "YYYY") == 0) {
      std::snprintf(buf, sizeof(buf), "%04d", dt.year);
      out += buf;
      i += 4;
    } else if (fmt.compare(i, 2, "YY") == 0) {
      std::snprintf(buf, sizeof(buf), "%02d", dt.year % 100);
      out += buf;
      i += 2;
    } else if (fmt.compare(i, 4, "MMMM") == 0) {
      if (zh) {
        std::snprintf(buf, sizeof(buf), "%d\xE6\x9C\x88", mon);
        out += buf;
      } else {
        out += kEnMonLong[mon - 1];
      }
      i += 4;
    } else if (fmt.compare(i, 3, "MMM") == 0) {
      if (zh) {
        std::snprintf(buf, sizeof(buf), "%d\xE6\x9C\x88", mon);
        out += buf;
      } else {
        out += kEnMonShort[mon - 1];
      }
      i += 3;
    } else if (fmt.compare(i, 2, "MM") == 0) {
      std::snprintf(buf, sizeof(buf), "%02d", mon);
      out += buf;
      i += 2;
    } else if (fmt[i] == 'M' &&
               (i == 0 || !is_ascii_alpha(fmt[i - 1])) &&
               (i + 1 >= fmt.size() || !is_ascii_alpha(fmt[i + 1]))) {
      std::snprintf(buf, sizeof(buf), "%d", mon);
      out += buf;
      i += 1;
    } else if (fmt.compare(i, 2, "DD") == 0) {
      std::snprintf(buf, sizeof(buf), "%02d", day);
      out += buf;
      i += 2;
    } else if (fmt[i] == 'D' &&
               (i == 0 || !is_ascii_alpha(fmt[i - 1])) &&
               (i + 1 >= fmt.size() || !is_ascii_alpha(fmt[i + 1]))) {
      std::snprintf(buf, sizeof(buf), "%d", day);
      out += buf;
      i += 1;
    } else if (fmt.compare(i, 4, "dddd") == 0) {
      out += zh ? kZhWdLong[dow - 1] : kEnWdLong[dow - 1];
      i += 4;
    } else if (fmt.compare(i, 3, "ddd") == 0) {
      out += zh ? kZhWdShort[dow - 1] : kEnWdShort[dow - 1];
      i += 3;
    } else if (fmt.compare(i, 2, "HH") == 0) {
      std::snprintf(buf, sizeof(buf), "%02d", h24);
      out += buf;
      i += 2;
    } else if (fmt.compare(i, 2, "hh") == 0) {
      std::snprintf(buf, sizeof(buf), "%02d", h12);
      out += buf;
      i += 2;
    } else if (fmt.compare(i, 2, "mm") == 0) {
      std::snprintf(buf, sizeof(buf), "%02d", min);
      out += buf;
      i += 2;
    } else if (fmt.compare(i, 2, "ss") == 0) {
      std::snprintf(buf, sizeof(buf), "%02d", sec);
      out += buf;
      i += 2;
    } else if (fmt[i] == 'A' &&
               (i == 0 || !is_ascii_alpha(fmt[i - 1])) &&
               (i + 1 >= fmt.size() || !is_ascii_alpha(fmt[i + 1]))) {
      out += ampm;
      i += 1;
    } else {
      out.push_back(fmt[i]);
      i += 1;
    }
  }
  return out;
}

// Formats the complete top-bar clock label.
// - When @custom_date_format is empty, preserves the GNOME default formatting
//   controlled by @show_date, @show_weekday, @use_24h, and @show_seconds.
// - When @custom_date_format is non-empty and contains time tokens, formats
//   the entire top-bar string directly.
// - When @custom_date_format is non-empty and date-only, uses it as the date
//   prefix (when @show_date is true) followed by the formatted time.
inline std::string format_top_bar_clock_text(
    const ClockDateTimeParts& dt,
    const std::string& custom_date_format,
    bool show_date,
    bool show_weekday,
    bool use_24h,
    bool show_seconds,
    bool zh) {
  const std::string clean_fmt = sanitize_clock_date_format(custom_date_format);
  if (!clean_fmt.empty() && clock_date_format_has_time_tokens(clean_fmt))
    return expand_custom_clock_format(clean_fmt, dt, zh);

  const int mon = (dt.month >= 1 && dt.month <= 12) ? dt.month : 1;
  const int day = (dt.day >= 1 && dt.day <= 31) ? dt.day : 1;
  const int dow = (dt.weekday >= 1 && dt.weekday <= 7) ? dt.weekday : 1;
  const int h24 = (dt.hour24 >= 0 && dt.hour24 <= 23) ? dt.hour24 : 0;
  const int h12 = (h24 % 12 == 0) ? 12 : (h24 % 12);
  const int min = (dt.minute >= 0 && dt.minute <= 59) ? dt.minute : 0;
  const int sec = (dt.second >= 0 && dt.second <= 59) ? dt.second : 0;

  static const char* const kEnMon[12] = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  static const char* const kEnWd[7] = {
      "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
  static const char* const kZhWd[7] = {
      "\xE5\x91\xA8\xE4\xB8\x80", "\xE5\x91\xA8\xE4\xBA\x8C",
      "\xE5\x91\xA8\xE4\xB8\x89", "\xE5\x91\xA8\xE5\x9B\x9B",
      "\xE5\x91\xA8\xE4\xBA\x94", "\xE5\x91\xA8\xE5\x85\xAD",
      "\xE5\x91\xA8\xE6\x97\xA5"};

  std::string out_text;
  if (!clean_fmt.empty()) {
    if (show_date) {
      out_text += expand_custom_clock_format(clean_fmt, dt, zh);
      if (show_weekday &&
          clean_fmt.find("ddd") == std::string::npos &&
          clean_fmt.find("%a") == std::string::npos &&
          clean_fmt.find("%A") == std::string::npos) {
        out_text += " ";
        out_text += zh ? kZhWd[dow - 1] : kEnWd[dow - 1];
      }
      out_text += " ";
    } else if (show_weekday) {
      out_text += zh ? kZhWd[dow - 1] : kEnWd[dow - 1];
      out_text += " ";
    }
  } else if (show_date) {
    if (zh) {
      char dbuf[48];
      std::snprintf(dbuf, sizeof(dbuf), "%d\xE6\x9C\x88%d\xE6\x97\xA5", mon, day);
      out_text += dbuf;
      if (show_weekday) {
        out_text += " ";
        out_text += kZhWd[dow - 1];
      }
      out_text += " ";
    } else {
      if (show_weekday) {
        out_text += kEnWd[dow - 1];
        out_text += " ";
      }
      char dbuf[32];
      std::snprintf(dbuf, sizeof(dbuf), "%s %d  ", kEnMon[mon - 1], day);
      out_text += dbuf;
    }
  } else if (show_weekday) {
    out_text += zh ? kZhWd[dow - 1] : kEnWd[dow - 1];
    out_text += " ";
  }

  char tbuf[32];
  if (use_24h) {
    if (show_seconds)
      std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d", h24, min, sec);
    else
      std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d", h24, min);
  } else {
    const char* ap = (h24 < 12) ? "AM" : "PM";
    if (show_seconds)
      std::snprintf(tbuf, sizeof(tbuf), "%d:%02d:%02d %s", h12, min, sec, ap);
    else
      std::snprintf(tbuf, sizeof(tbuf), "%d:%02d %s", h12, min, ap);
  }
  out_text += tbuf;
  return out_text;
}

}  // namespace winome
