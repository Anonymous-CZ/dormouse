// SVG path 解析：M/m L/l H/h V/v C/c S/s Q/q T/t A/a Z/z。
//
// 曲线与圆弧按足够密的步长展平成折线（24×24 图标放大到 30px 时每段亚像素级），
// 交给 GDI+ 用圆头圆角描边，视觉与浏览器渲染 Lucide SVG 一致。
#include "gui/svg_path.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdlib>

namespace gui::svg_path {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ','; }

void skip_sep(const std::string& d, std::size_t& i) {
  while (i < d.size() && is_ws(d[i])) ++i;
}

bool read_number(const std::string& d, std::size_t& i, float& out) {
  skip_sep(d, i);
  const std::size_t start = i;
  if (i < d.size() && (d[i] == '+' || d[i] == '-')) ++i;
  bool has_digits = false;
  while (i < d.size() && std::isdigit(static_cast<unsigned char>(d[i]))) {
    ++i;
    has_digits = true;
  }
  if (i < d.size() && d[i] == '.') {
    ++i;
    while (i < d.size() && std::isdigit(static_cast<unsigned char>(d[i]))) {
      ++i;
      has_digits = true;
    }
  }
  if (!has_digits) {
    i = start;
    return false;
  }
  // 科学计数法（Lucide 目前不用，但 SVG 数字语法允许）。
  if (i < d.size() && (d[i] == 'e' || d[i] == 'E')) {
    std::size_t save = i++;
    if (i < d.size() && (d[i] == '+' || d[i] == '-')) ++i;
    bool exp_digits = false;
    while (i < d.size() && std::isdigit(static_cast<unsigned char>(d[i]))) {
      ++i;
      exp_digits = true;
    }
    if (!exp_digits) i = save;
  }
  out = std::strtof(d.substr(start, i - start).c_str(), nullptr);
  return true;
}

bool read_flag(const std::string& d, std::size_t& i, bool& out) {
  skip_sep(d, i);
  if (i >= d.size()) return false;
  if (d[i] == '0' || d[i] == '1') {
    out = (d[i] == '1');
    ++i;
    return true;
  }
  return false;
}

float dist(Point a, Point b) {
  return std::hypot(b.first - a.first, b.second - a.second);
}

Point lerp_cubic(Point p0, Point p1, Point p2, Point p3, float t) {
  const float u = 1.0f - t;
  const float a = u * u * u;
  const float b = 3.0f * u * u * t;
  const float c = 3.0f * u * t * t;
  const float e = t * t * t;
  return {a * p0.first + b * p1.first + c * p2.first + e * p3.first,
          a * p0.second + b * p1.second + c * p2.second + e * p3.second};
}

void append_cubic(Polyline& poly, Point p0, Point p1, Point p2, Point p3) {
  const float len = dist(p0, p1) + dist(p1, p2) + dist(p2, p3);
  const int steps = std::clamp(static_cast<int>(std::ceil(len / 1.2f)), 4, 64);
  for (int k = 1; k <= steps; ++k) {
    poly.push_back(lerp_cubic(p0, p1, p2, p3, static_cast<float>(k) / static_cast<float>(steps)));
  }
}

void append_quad(Polyline& poly, Point p0, Point p1, Point p2) {
  // 二次贝塞尔提升为三次：CP1 = P0 + 2/3(P1-P0)，CP2 = P2 + 2/3(P1-P2)。
  const Point c1{p0.first + (p1.first - p0.first) * 2.0f / 3.0f,
                 p0.second + (p1.second - p0.second) * 2.0f / 3.0f};
  const Point c2{p2.first + (p1.first - p2.first) * 2.0f / 3.0f,
                 p2.second + (p1.second - p2.second) * 2.0f / 3.0f};
  append_cubic(poly, p0, c1, c2, p2);
}

// SVG 椭圆弧 → 圆心参数化 → 采样折线。采用规范附录 F.6 的端点转圆心公式，
// 支持 x-axis-rotation、large-arc-flag 与 sweep-flag。
void append_arc(Polyline& poly, Point from, float rx, float ry, float rotation_deg, bool large,
                bool sweep, Point to) {
  if ((from.first == to.first && from.second == to.second) || rx == 0.0f || ry == 0.0f) {
    poly.push_back(to);
    return;
  }
  rx = std::fabs(rx);
  ry = std::fabs(ry);
  const float phi = rotation_deg * kPi / 180.0f;
  const float cos_phi = std::cos(phi);
  const float sin_phi = std::sin(phi);
  const float dx2 = (from.first - to.first) * 0.5f;
  const float dy2 = (from.second - to.second) * 0.5f;
  const float x1p = cos_phi * dx2 + sin_phi * dy2;
  const float y1p = -sin_phi * dx2 + cos_phi * dy2;

  const float rx2 = rx * rx;
  const float ry2 = ry * ry;
  const float x1p2 = x1p * x1p;
  const float y1p2 = y1p * y1p;
  const float lambda = x1p2 / rx2 + y1p2 / ry2;
  if (lambda > 1.0f) {
    const float k = std::sqrt(lambda);
    rx *= k;
    ry *= k;
  }
  const float denom = rx * rx * y1p2 + ry * ry * x1p2;
  float coef = 0.0f;
  if (denom > 0.0f) {
    const float num = std::max(0.0f, rx * rx * ry * ry - rx * rx * y1p2 - ry * ry * x1p2);
    coef = std::sqrt(num / denom) * ((large != sweep) ? 1.0f : -1.0f);
  }
  const float cxp = coef * (rx * y1p / ry);
  const float cyp = coef * (-ry * x1p / rx);
  const float cx = cos_phi * cxp - sin_phi * cyp + (from.first + to.first) * 0.5f;
  const float cy = sin_phi * cxp + cos_phi * cyp + (from.second + to.second) * 0.5f;

  auto angle = [](float ux, float uy, float vx, float vy) {
    const float dot = ux * vx + uy * vy;
    const float cross = ux * vy - uy * vx;
    return std::atan2(cross, dot);
  };
  const float ux = (x1p - cxp) / rx;
  const float uy = (y1p - cyp) / ry;
  const float vx = (-x1p - cxp) / rx;
  const float vy = (-y1p - cyp) / ry;
  float theta = angle(1.0f, 0.0f, ux, uy);
  float delta = angle(ux, uy, vx, vy);
  if (!sweep && delta > 0.0f) delta -= kTwoPi;
  if (sweep && delta < 0.0f) delta += kTwoPi;

  const int steps =
      std::clamp(static_cast<int>(std::ceil(std::fabs(delta) / kPi * 36.0f)), 2, 180);
  for (int k = 1; k <= steps; ++k) {
    const float t = theta + delta * (static_cast<float>(k) / static_cast<float>(steps));
    const float ct = std::cos(t);
    const float st = std::sin(t);
    poly.push_back(
        {cx + rx * ct * cos_phi - ry * st * sin_phi, cy + rx * ct * sin_phi + ry * st * cos_phi});
  }
}

void flush_poly(Polylines& out, Polyline& poly) {
  if (poly.size() > 1) out.push_back(std::move(poly));
  poly.clear();
}

}  // namespace

Polylines parse(const std::string& d) {
  Polylines out;
  Polyline poly;
  Point cur{0.0f, 0.0f};
  Point start{0.0f, 0.0f};
  Point last_cubic_ctrl{0.0f, 0.0f};
  Point last_quad_ctrl{0.0f, 0.0f};
  char prev_seg = 0;
  char cmd = 0;
  std::size_t i = 0;

  auto ensure_poly = [&]() {
    if (poly.empty()) poly.push_back(cur);
  };

  while (true) {
    skip_sep(d, i);
    if (i >= d.size()) break;
    if (std::isalpha(static_cast<unsigned char>(d[i]))) {
      cmd = d[i++];
    } else if (cmd == 0) {
      break;
    }

    switch (cmd) {
      case 'M':
      case 'm': {
        float x = 0.0f, y = 0.0f;
        if (!read_number(d, i, x) || !read_number(d, i, y)) {
          i = d.size();
          break;
        }
        flush_poly(out, poly);
        if (cmd == 'm') {
          cur = {cur.first + x, cur.second + y};
        } else {
          cur = {x, y};
        }
        start = cur;
        poly.push_back(cur);
        prev_seg = 'M';
        // 同一 M/m 后面跟多组坐标时，按规范视为隐式 L/l。
        cmd = (cmd == 'm') ? 'l' : 'L';
        break;
      }
      case 'L':
      case 'l': {
        float x = 0.0f, y = 0.0f;
        if (!read_number(d, i, x) || !read_number(d, i, y)) {
          i = d.size();
          break;
        }
        ensure_poly();
        if (cmd == 'l') {
          cur = {cur.first + x, cur.second + y};
        } else {
          cur = {x, y};
        }
        poly.push_back(cur);
        prev_seg = 'L';
        break;
      }
      case 'H':
      case 'h': {
        float x = 0.0f;
        if (!read_number(d, i, x)) {
          i = d.size();
          break;
        }
        ensure_poly();
        cur.first = (cmd == 'h') ? cur.first + x : x;
        poly.push_back(cur);
        prev_seg = 'H';
        break;
      }
      case 'V':
      case 'v': {
        float y = 0.0f;
        if (!read_number(d, i, y)) {
          i = d.size();
          break;
        }
        ensure_poly();
        cur.second = (cmd == 'v') ? cur.second + y : y;
        poly.push_back(cur);
        prev_seg = 'V';
        break;
      }
      case 'C':
      case 'c': {
        float x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f, x = 0.0f, y = 0.0f;
        if (!read_number(d, i, x1) || !read_number(d, i, y1) || !read_number(d, i, x2) ||
            !read_number(d, i, y2) || !read_number(d, i, x) || !read_number(d, i, y)) {
          i = d.size();
          break;
        }
        ensure_poly();
        const Point p0 = cur;
        Point p1 = {x1, y1};
        Point p2 = {x2, y2};
        Point p3 = {x, y};
        if (cmd == 'c') {
          p1 = {p0.first + x1, p0.second + y1};
          p2 = {p0.first + x2, p0.second + y2};
          p3 = {p0.first + x, p0.second + y};
        }
        append_cubic(poly, p0, p1, p2, p3);
        last_cubic_ctrl = p2;
        cur = p3;
        prev_seg = 'C';
        break;
      }
      case 'S':
      case 's': {
        float x2 = 0.0f, y2 = 0.0f, x = 0.0f, y = 0.0f;
        if (!read_number(d, i, x2) || !read_number(d, i, y2) || !read_number(d, i, x) ||
            !read_number(d, i, y)) {
          i = d.size();
          break;
        }
        ensure_poly();
        const Point p0 = cur;
        const Point p1 = (prev_seg == 'C' || prev_seg == 'S')
                              ? Point{2.0f * p0.first - last_cubic_ctrl.first,
                                      2.0f * p0.second - last_cubic_ctrl.second}
                              : p0;
        Point p2 = {x2, y2};
        Point p3 = {x, y};
        if (cmd == 's') {
          p2 = {p0.first + x2, p0.second + y2};
          p3 = {p0.first + x, p0.second + y};
        }
        append_cubic(poly, p0, p1, p2, p3);
        last_cubic_ctrl = p2;
        cur = p3;
        prev_seg = 'S';
        break;
      }
      case 'Q':
      case 'q': {
        float x1 = 0.0f, y1 = 0.0f, x = 0.0f, y = 0.0f;
        if (!read_number(d, i, x1) || !read_number(d, i, y1) || !read_number(d, i, x) ||
            !read_number(d, i, y)) {
          i = d.size();
          break;
        }
        ensure_poly();
        const Point p0 = cur;
        Point p1 = {x1, y1};
        Point p2 = {x, y};
        if (cmd == 'q') {
          p1 = {p0.first + x1, p0.second + y1};
          p2 = {p0.first + x, p0.second + y};
        }
        append_quad(poly, p0, p1, p2);
        last_quad_ctrl = p1;
        cur = p2;
        prev_seg = 'Q';
        break;
      }
      case 'T':
      case 't': {
        float x = 0.0f, y = 0.0f;
        if (!read_number(d, i, x) || !read_number(d, i, y)) {
          i = d.size();
          break;
        }
        ensure_poly();
        const Point p0 = cur;
        const Point p1 = (prev_seg == 'Q' || prev_seg == 'T')
                             ? Point{2.0f * p0.first - last_quad_ctrl.first,
                                     2.0f * p0.second - last_quad_ctrl.second}
                             : p0;
        const Point p2 = (cmd == 't') ? Point{p0.first + x, p0.second + y} : Point{x, y};
        append_quad(poly, p0, p1, p2);
        last_quad_ctrl = p1;
        cur = p2;
        prev_seg = 'T';
        break;
      }
      case 'A':
      case 'a': {
        float rx = 0.0f, ry = 0.0f, rot = 0.0f, x = 0.0f, y = 0.0f;
        bool large = false, sweep = false;
        if (!read_number(d, i, rx) || !read_number(d, i, ry) || !read_number(d, i, rot) ||
            !read_flag(d, i, large) || !read_flag(d, i, sweep) || !read_number(d, i, x) ||
            !read_number(d, i, y)) {
          i = d.size();
          break;
        }
        ensure_poly();
        const Point p0 = cur;
        const Point p1 = (cmd == 'a') ? Point{p0.first + x, p0.second + y} : Point{x, y};
        append_arc(poly, p0, rx, ry, rot, large, sweep, p1);
        cur = p1;
        prev_seg = 'A';
        break;
      }
      case 'Z':
      case 'z': {
        ensure_poly();
        if (!poly.empty() && (poly.back().first != start.first || poly.back().second != start.second)) {
          poly.push_back(start);
        }
        flush_poly(out, poly);
        cur = start;
        prev_seg = 'Z';
        break;
      }
      default:
        // 未知命令：跳过命令字母后若没有可读参数就停止，避免死循环。
        {
          float dummy = 0.0f;
          if (!read_number(d, i, dummy)) i = d.size();
        }
        break;
    }
  }
  flush_poly(out, poly);
  return out;
}

Bounds bounds(const Polylines& paths) {
  Bounds out;
  for (const auto& poly : paths) {
    for (const auto& point : poly) {
      if (!out.valid) {
        out.min_x = out.max_x = point.first;
        out.min_y = out.max_y = point.second;
        out.valid = true;
      } else {
        out.min_x = std::min(out.min_x, point.first);
        out.min_y = std::min(out.min_y, point.second);
        out.max_x = std::max(out.max_x, point.first);
        out.max_y = std::max(out.max_y, point.second);
      }
    }
  }
  return out;
}

}  // namespace gui::svg_path
