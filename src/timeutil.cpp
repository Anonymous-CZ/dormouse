// 时间工具实现：Howard Hinnant 公历算法（epoch 天数 ↔ 公历日期）。
#include "timeutil.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace timeutil {
namespace {

// 地板除与地板模（处理负数）。
int64_t floor_div(int64_t a, int64_t b) {
  int64_t q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0))) {
    q -= 1;
  }
  return q;
}

int64_t floor_mod(int64_t a, int64_t b) { return a - floor_div(a, b) * b; }

// 公历 (y, m, d) → 自 1970-01-01 的天数。
int64_t days_from_civil(int64_t y, int64_t m, int64_t d) {
  int64_t yy = (m <= 2) ? (y - 1) : y;
  int64_t era = (yy >= 0) ? yy : (yy - 399);
  era /= 400;
  int64_t yoe = yy - era * 400;  // [0, 399]
  int64_t mp = floor_mod(m + 9, 12);  // [0, 11] 3月=0
  int64_t doy = (153 * mp + 2) / 5 + d - 1;  // [0, 365]
  int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;  // [0, 146096]
  return era * 146097 + doe - 719468;
}

// 自 1970-01-01 的天数 → 公历 (y, m, d)。
void civil_from_days(int64_t z, int64_t* y, int64_t* m, int64_t* d) {
  z += 719468;
  int64_t era = (z >= 0) ? z : (z - 146096);
  era /= 146097;
  int64_t doe = z - era * 146097;  // [0, 146096]
  int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;  // [0, 399]
  int64_t yy = yoe + era * 400;
  int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);  // [0, 365]
  int64_t mp = (5 * doy + 2) / 153;  // [0, 11]
  int64_t dd = doy - (153 * mp + 2) / 5 + 1;  // [1, 31]
  int64_t mm = (mp < 10) ? (mp + 3) : (mp - 9);  // [1, 12]
  *y = (mm <= 2) ? (yy + 1) : yy;
  *m = mm;
  *d = dd;
}

// 解析 "HH[:MM[:SS]]"。
bool parse_hms(const std::string& s, int64_t* h, int64_t* mi, int64_t* sec) {
  int64_t vals[3] = {0, 0, 0};
  int count = 0;
  std::string cur;
  // 手工切分冒号分隔段
  for (size_t i = 0; i <= s.size(); ++i) {
    if (i == s.size() || s[i] == ':') {
      if (count >= 3) return false;
      char* endp = nullptr;
      long long v = std::strtoll(cur.c_str(), &endp, 10);
      if (cur.empty() || endp == nullptr || *endp != '\0') return false;
      vals[count++] = static_cast<int64_t>(v);
      cur.clear();
    } else {
      cur.push_back(s[i]);
    }
  }
  if (count == 0) return false;
  int64_t hh = vals[0];
  int64_t mm = count > 1 ? vals[1] : 0;
  int64_t ss = count > 2 ? vals[2] : 0;
  if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59) return false;
  *h = hh;
  *mi = mm;
  *sec = ss;
  return true;
}

// 解析 "YYYY-MM-DD"。
bool parse_ymd(const std::string& s, int64_t* y, int64_t* mo, int64_t* d) {
  int64_t vals[3] = {0, 0, 0};
  int count = 0;
  std::string cur;
  for (size_t i = 0; i <= s.size(); ++i) {
    if (i == s.size() || s[i] == '-') {
      if (count >= 3) return false;
      char* endp = nullptr;
      long long v = std::strtoll(cur.c_str(), &endp, 10);
      if (cur.empty() || endp == nullptr || *endp != '\0') return false;
      vals[count++] = static_cast<int64_t>(v);
      cur.clear();
    } else {
      cur.push_back(s[i]);
    }
  }
  if (count != 3) return false;
  if (vals[1] < 1 || vals[1] > 12 || vals[2] < 1 || vals[2] > 31) return false;
  *y = vals[0];
  *mo = vals[1];
  *d = vals[2];
  return true;
}

}  // namespace

Wall epoch_ms_to_wall(int64_t epoch_ms, int64_t offset_ms) {
  int64_t local = epoch_ms + offset_ms;
  int64_t days = floor_div(local, 86400000);
  int64_t rem = floor_mod(local, 86400000);
  int64_t y = 0, mo = 0, d = 0;
  civil_from_days(days, &y, &mo, &d);
  Wall w;
  w.y = y;
  w.mo = mo;
  w.d = d;
  w.h = rem / 3600000;
  w.mi = (rem / 60000) % 60;
  w.s = (rem / 1000) % 60;
  return w;
}

int64_t wall_to_epoch_ms(const Wall& w, int64_t offset_ms) {
  int64_t days = days_from_civil(w.y, w.mo, w.d);
  int64_t secs_of_day = w.h * 3600 + w.mi * 60 + w.s;
  return days * 86400000 + secs_of_day * 1000 - offset_ms;
}

std::string fmt_local(int64_t epoch_ms, int64_t offset_ms) {
  Wall w = epoch_ms_to_wall(epoch_ms, offset_ms);
  char buf[32];
  snprintf(buf, sizeof(buf), "%04lld-%02lld-%02lld %02lld:%02lld:%02lld",
           static_cast<long long>(w.y), static_cast<long long>(w.mo),
           static_cast<long long>(w.d), static_cast<long long>(w.h),
           static_cast<long long>(w.mi), static_cast<long long>(w.s));
  return std::string(buf);
}

int64_t resolve_at(const std::string& expr, int64_t now_epoch_ms, int64_t offset_ms) {
  // 去除首尾空白
  size_t begin = expr.find_first_not_of(" \t\r\n");
  size_t end = expr.find_last_not_of(" \t\r\n");
  std::string text = (begin == std::string::npos) ? "" : expr.substr(begin, end - begin + 1);
  if (text.empty()) {
    throw std::runtime_error("时间为空");
  }
  Wall now_wall = epoch_ms_to_wall(now_epoch_ms, offset_ms);

  // 含日期部分：以 - / . 作为日期分隔符（'/' 与 '.' 统一替换为 '-'）
  size_t pos = text.find_first_of("-/.");
  if (pos != std::string::npos) {
    if (pos == 0) {
      throw std::runtime_error("日期格式错误");
    }
    std::string date_part;
    std::string time_part;
    size_t sp = text.find(' ');
    if (sp != std::string::npos) {
      date_part = text.substr(0, sp);
      time_part = text.substr(sp + 1);
    } else {
      date_part = text;
    }
    // 统一分隔符
    for (char& c : date_part) {
      if (c == '/' || c == '.') c = '-';
    }
    // 去除 time_part 首尾空白
    size_t tb = time_part.find_first_not_of(" \t\r\n");
    size_t te = time_part.find_last_not_of(" \t\r\n");
    if (tb != std::string::npos) {
      time_part = time_part.substr(tb, te - tb + 1);
    } else {
      time_part.clear();
    }
    // 去除 date_part 首尾空白
    size_t db = date_part.find_first_not_of(" \t\r\n");
    size_t de = date_part.find_last_not_of(" \t\r\n");
    if (db != std::string::npos) {
      date_part = date_part.substr(db, de - db + 1);
    }
    int64_t y = 0, mo = 0, d = 0;
    if (!parse_ymd(date_part, &y, &mo, &d)) {
      throw std::runtime_error("日期格式应为 YYYY-MM-DD");
    }
    int64_t h = 0, mi = 0, s = 0;
    if (!time_part.empty()) {
      if (!parse_hms(time_part, &h, &mi, &s)) {
        throw std::runtime_error("时间格式应为 HH:MM 或 HH:MM:SS");
      }
    }
    Wall w;
    w.y = y;
    w.mo = mo;
    w.d = d;
    w.h = h;
    w.mi = mi;
    w.s = s;
    return wall_to_epoch_ms(w, offset_ms);
  }

  // 纯时刻 "HH:MM[:SS]"
  int64_t h = 0, mi = 0, s = 0;
  if (!parse_hms(text, &h, &mi, &s)) {
    throw std::runtime_error("时间格式应为 HH:MM 或 HH:MM:SS");
  }
  Wall wall = now_wall;
  wall.h = h;
  wall.mi = mi;
  wall.s = s;
  int64_t due = wall_to_epoch_ms(wall, offset_ms);
  if (due <= now_epoch_ms) {
    // 已过 → 明天
    due += 86400000;
  }
  return due;
}

}  // namespace timeutil
