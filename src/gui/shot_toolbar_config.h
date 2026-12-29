// 截图工具栏的可配置模型（3.42.0）——普通截图覆盖层与长截图会话共用的**唯一真源**。
//
// 为什么单独成文件、且刻意不 include <windows.h>/<gdiplus.h>：
//   · 「显示哪些按钮、按什么顺序、每个按钮的快捷键」这三件事必须能被单测钉死；
//     一旦写进绘制函数（画的时候顺手判一下）就再也测不了，而「改了顺序后 Ctrl+2
//     选中的不是第二个按钮」「删掉的按钮还占着键位」这类错误在截图上肉眼极难复现。
//   · 覆盖层、长截图、贴图编辑三处都要按同一份配置渲染与派发键位，各写一份必然漂移。
//
// 模型约定（改之前先读完）：
//   · items 的数组顺序就是工具栏从左到右的视觉顺序；用户拖拽重排改的就是它。
//   · Colors / Thickness 是「整块 section」：可整块显示/隐藏、可整块排序，但不逐格
//     配置快捷键（色块仍是 Shift+1..9、线宽仍是 [ ] 的位置语义，见 shot_toolbar.h）。
//   · 每个可配项最多一条 Chord。裸键（无修饰键）允许用于覆盖层；长截图会话只把
//     「含修饰键」的 chord 注册成 RegisterHotKey（裸键会抢占页面打字），按钮点击不受限。
//   · 保留键（Esc / Enter / Delete / Backspace / 方向键 / Tab / 空格 / [ / ]）不允许
//     分配给可配项 —— 它们有固定的运行语义（取消、确认、微移选区、调线宽…）。
#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

#include "gui/annot_math.h"
#include "gui/hotkey_math.h"
#include "nlohmann/json.hpp"

namespace gui::shot_toolbar_config {

// 工具条所属场景（决定某项是否出现）。位掩码，便于一个 ItemId 描述多个场景。
enum class BarScope : uint8_t { Overlay = 1, Scroll = 2, PinEdit = 4 };

inline bool scope_has(BarScope scope, BarScope bit) {
  return (static_cast<uint8_t>(scope) & static_cast<uint8_t>(bit)) != 0;
}

// 工具条上的一个可配项。取值顺序即 ItemId 的整数编码（不要插入哨兵之外的洞）。
enum class ItemId {
  Pointer = 0,
  Rect,
  Ellipse,
  Line,
  Arrow,
  Pen,
  Marker,
  Mosaic,
  Text,
  Number,
  Spot,
  Lens,
  Colors,     // 9 色整块
  Thickness,  // 5 线宽整块
  Undo,
  Redo,
  Clear,      // 仅长截图 / 贴图编辑
  Close,
  Save,
  Pin,
  Copy,
  Count
};

inline constexpr int kItemCount = static_cast<int>(ItemId::Count);

// 一条快捷键：修饰键掩码（hotkey_math::kMod*）+ 主键虚拟键码。vk == 0 表示未设置。
struct Chord {
  uint8_t mods = 0;
  int vk = 0;
  bool set() const { return vk != 0; }
  bool operator==(const Chord& o) const { return mods == o.mods && vk == o.vk; }
  bool operator!=(const Chord& o) const { return !(*this == o); }
};

struct Item {
  ItemId id = ItemId::Pointer;
  bool visible = true;
  Chord shortcut;
};

struct Config {
  std::vector<Item> items;
};

// ───────────────────────── 文案 / 配置串 ─────────────────────────

// ItemId → 稳定配置串（落盘用，ASCII）。与 item_from_key 互逆。
inline const char* item_key(ItemId id) {
  switch (id) {
    case ItemId::Pointer:
      return "pointer";
    case ItemId::Rect:
      return "rect";
    case ItemId::Ellipse:
      return "ellipse";
    case ItemId::Line:
      return "line";
    case ItemId::Arrow:
      return "arrow";
    case ItemId::Pen:
      return "pen";
    case ItemId::Marker:
      return "marker";
    case ItemId::Mosaic:
      return "mosaic";
    case ItemId::Text:
      return "text";
    case ItemId::Number:
      return "number";
    case ItemId::Spot:
      return "spot";
    case ItemId::Lens:
      return "lens";
    case ItemId::Colors:
      return "colors";
    case ItemId::Thickness:
      return "thickness";
    case ItemId::Undo:
      return "undo";
    case ItemId::Redo:
      return "redo";
    case ItemId::Clear:
      return "clear";
    case ItemId::Close:
      return "close";
    case ItemId::Save:
      return "save";
    case ItemId::Pin:
      return "pin";
    case ItemId::Copy:
      return "copy";
    default:
      return "";
  }
}

inline bool item_from_key(const std::string& key, ItemId& out) {
  for (int i = 0; i < kItemCount; ++i) {
    const ItemId id = static_cast<ItemId>(i);
    if (key == item_key(id)) {
      out = id;
      return true;
    }
  }
  return false;
}

// ItemId → 界面名称。工具项复用 annot_math 的 tool_label，保证与标注工具同名。
inline const char* item_label(ItemId id) {
  using gui::annot_math::Tool;
  using gui::annot_math::tool_label;
  switch (id) {
    case ItemId::Pointer:
      return "指针 / 移动";
    case ItemId::Rect:
      return tool_label(Tool::Rect);
    case ItemId::Ellipse:
      return tool_label(Tool::Ellipse);
    case ItemId::Line:
      return tool_label(Tool::Line);
    case ItemId::Arrow:
      return tool_label(Tool::Arrow);
    case ItemId::Pen:
      return tool_label(Tool::Pen);
    case ItemId::Marker:
      return tool_label(Tool::Marker);
    case ItemId::Mosaic:
      return tool_label(Tool::Mosaic);
    case ItemId::Text:
      return tool_label(Tool::Text);
    case ItemId::Number:
      return tool_label(Tool::Number);
    case ItemId::Spot:
      return tool_label(Tool::Spot);
    case ItemId::Lens:
      return tool_label(Tool::Lens);
    case ItemId::Colors:
      return "颜色";
    case ItemId::Thickness:
      return "线宽";
    case ItemId::Undo:
      return "撤销";
    case ItemId::Redo:
      return "重做";
    case ItemId::Clear:
      return "清空标注";
    case ItemId::Close:
      return "关闭";
    case ItemId::Save:
      return "另存为";
    case ItemId::Pin:
      return "贴图";
    case ItemId::Copy:
      return "复制";
    default:
      return "?";
  }
}

// 某项是否出现在指定场景。
inline bool is_applicable(ItemId id, BarScope scope) {
  switch (id) {
    case ItemId::Clear:
      // 覆盖层没有「清空」按钮（历史上就没有），只给长截图 / 贴图编辑。
      return scope_has(scope, BarScope::Scroll) || scope_has(scope, BarScope::PinEdit);
    case ItemId::Pin:
      // 贴图编辑窗口里再贴一张没有意义，只给覆盖层 / 长截图。
      return scope_has(scope, BarScope::Overlay) || scope_has(scope, BarScope::Scroll);
    case ItemId::Copy:
    case ItemId::Save:
      // 贴图编辑的「完成」就是写回，复制 / 另存为只属于截图 / 长截图。
      return scope_has(scope, BarScope::Overlay) || scope_has(scope, BarScope::Scroll);
    default:
      return true;
  }
}

// ───────────────────────── 快捷键 chord ─────────────────────────

namespace detail {

inline std::string lower_copy(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

inline std::string trim_copy(const std::string& s) {
  std::size_t a = 0;
  std::size_t b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
  return s.substr(a, b - a);
}

inline std::vector<std::string> split_plus(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == '+') {
      out.push_back(trim_copy(cur));
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  out.push_back(trim_copy(cur));
  return out;
}

inline uint8_t mod_from_word(const std::string& w) {
  if (w == "ctrl" || w == "control") return hotkey_math::kModCtrl;
  if (w == "alt" || w == "menu") return hotkey_math::kModAlt;
  if (w == "shift") return hotkey_math::kModShift;
  if (w == "win" || w == "windows" || w == "super" || w == "meta") return hotkey_math::kModWin;
  return 0;
}

}  // namespace detail

// 是否保留键（不可分配给可配项）。
inline bool is_reserved_vk(int vk) {
  using namespace hotkey_math;
  switch (vk) {
    case kVkEscape:
    case kVkEnter:
    case kVkBack:
    case kVkDelete:
    case kVkTab:
    case kVkLeft:
    case kVkRight:
    case kVkUp:
    case kVkDown:
    case kVkSpace:
    case 0xDB:  // VK_OEM_4 '['
    case 0xDD:  // VK_OEM_6 ']'
      return true;
    default:
      return false;
  }
}

// 配置串 → chord。接受 "ctrl+shift+k" / "k" / "f5" / 空串或 "none"（=未设置）。
inline bool parse_chord(const std::string& raw, Chord& out) {
  out = Chord{};
  const std::string s = detail::trim_copy(raw);
  if (s.empty()) return true;
  const std::string low = detail::lower_copy(s);
  if (low == "none") return true;

  const std::vector<std::string> tokens = detail::split_plus(low);
  uint8_t mods = 0;
  int key_vk = 0;
  bool has_key = false;
  for (const std::string& token : tokens) {
    if (token.empty()) return false;  // "ctrl+" / "++k"
    const uint8_t mod = detail::mod_from_word(token);
    if (mod != 0) {
      if ((mods & mod) != 0) return false;  // 重复修饰键
      mods = static_cast<uint8_t>(mods | mod);
      continue;
    }
    const int vk = hotkey_math::vk_from_word(token);
    if (vk == 0 || has_key || hotkey_math::is_modifier_vk(vk)) return false;
    key_vk = vk;
    has_key = true;
  }
  if (!has_key) return false;                     // 只有修饰键，没有主键
  if (is_reserved_vk(key_vk)) return false;       // 保留键不可分配
  out.mods = mods;
  out.vk = key_vk;
  return true;
}

// chord → 配置串（规范化：修饰键固定 ctrl→alt→shift→win）。未设置返回空串。
inline std::string chord_to_key(const Chord& chord) {
  if (!chord.set()) return std::string();
  std::string out;
  const auto append = [&out](const std::string& w) {
    if (!out.empty()) out += "+";
    out += w;
  };
  if (chord.mods & hotkey_math::kModCtrl) append("ctrl");
  if (chord.mods & hotkey_math::kModAlt) append("alt");
  if (chord.mods & hotkey_math::kModShift) append("shift");
  if (chord.mods & hotkey_math::kModWin) append("win");
  const std::string w = hotkey_math::word_from_vk(chord.vk);
  if (w.empty()) return std::string();  // 不可还原的主键：不写出垃圾配置
  append(w);
  return out;
}

// chord → 界面文案（"Ctrl+Shift+K" / "R"）。未设置返回空串。
inline std::string chord_label(const Chord& chord) {
  if (!chord.set()) return std::string();
  std::string out;
  const auto append = [&out](const std::string& t) {
    if (!out.empty()) out += "+";
    out += t;
  };
  if (chord.mods & hotkey_math::kModCtrl) append("Ctrl");
  if (chord.mods & hotkey_math::kModAlt) append("Alt");
  if (chord.mods & hotkey_math::kModShift) append("Shift");
  if (chord.mods & hotkey_math::kModWin) append("Win");
  std::string w = hotkey_math::word_from_vk(chord.vk);
  if (w.empty()) return std::string();
  // 单字符键名统一大写，读起来像键帽。
  if (w.size() == 1) w[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(w[0])));
  append(w);
  return out;
}

// ───────────────────────── 默认值 / 持久化 ─────────────────────────

inline Chord key_chord(int vk, uint8_t mods = 0) {
  Chord c;
  c.mods = mods;
  c.vk = vk;
  return c;
}

// 出厂配置：前 9 个工具默认 Ctrl+1..9（按可见顺序选工具），其余工具用字母助记，动作 Ctrl+字母。
inline Config defaults() {
  Config cfg;
  const auto add = [&cfg](ItemId id, bool vis, Chord sc) {
    cfg.items.push_back(Item{id, vis, sc});
  };
  using hotkey_math::kModCtrl;
  // 指针 + 11 工具（次序逐字对齐 shot_toolbar_order.h 的默认次序）。
  add(ItemId::Pointer, true, key_chord('1', kModCtrl));
  add(ItemId::Rect, true, key_chord('2', kModCtrl));
  add(ItemId::Arrow, true, key_chord('3', kModCtrl));
  add(ItemId::Ellipse, true, key_chord('4', kModCtrl));
  add(ItemId::Line, true, key_chord('5', kModCtrl));
  add(ItemId::Pen, true, key_chord('6', kModCtrl));
  add(ItemId::Marker, true, key_chord('7', kModCtrl));
  add(ItemId::Mosaic, true, key_chord('8', kModCtrl));
  add(ItemId::Text, true, key_chord('9', kModCtrl));
  add(ItemId::Number, true, key_chord('N'));
  add(ItemId::Spot, true, key_chord('S'));
  add(ItemId::Lens, true, key_chord('D'));
  // 色板 / 线宽整块（无独立快捷键，位置语义）。
  add(ItemId::Colors, true, Chord{});
  add(ItemId::Thickness, true, Chord{});
  // 动作。
  add(ItemId::Clear, true, Chord{});
  add(ItemId::Undo, true, key_chord('Z', kModCtrl));
  add(ItemId::Redo, true, key_chord('Y', kModCtrl));
  add(ItemId::Close, true, Chord{});  // Esc 为固定系统键
  add(ItemId::Save, true, key_chord('S', kModCtrl));
  add(ItemId::Pin, true, key_chord('T', kModCtrl));
  add(ItemId::Copy, true, key_chord('C', kModCtrl));
  return cfg;
}

inline int index_of(const Config& cfg, ItemId id) {
  for (int i = 0; i < static_cast<int>(cfg.items.size()); ++i) {
    if (cfg.items[static_cast<std::size_t>(i)].id == id) return i;
  }
  return -1;
}

// 3.42.0 及更早的出厂快捷键是「工具裸字母」（V/R/A/E/L/P/H/M/T/N/S/D）。
// 3.42.x 起改为「前 9 个工具 Ctrl+1..9」。读取旧配置文件时，如果某个工具还是**旧出厂裸字母**
// （说明用户没动过它），就换成新出厂 chord；用户自改过的键（带修饰键或非旧字母）原样保留。
// 不迁移的话，老用户升级后设置页仍显示字母、Ctrl+1..9 形同虚设（用户实测反馈）。
inline int legacy_tool_letter(ItemId id) {
  switch (id) {
    case ItemId::Pointer: return 'V';
    case ItemId::Rect: return 'R';
    case ItemId::Arrow: return 'A';
    case ItemId::Ellipse: return 'E';
    case ItemId::Line: return 'L';
    case ItemId::Pen: return 'P';
    case ItemId::Marker: return 'H';
    case ItemId::Mosaic: return 'M';
    case ItemId::Text: return 'T';
    case ItemId::Number: return 'N';
    case ItemId::Spot: return 'S';
    case ItemId::Lens: return 'D';
    default: return 0;
  }
}

inline void migrate_legacy_shortcuts(Config& cfg) {
  const Config def = defaults();
  for (Item& it : cfg.items) {
    if (!it.shortcut.set() || it.shortcut.mods != 0) continue;
    if (it.shortcut.vk != legacy_tool_letter(it.id)) continue;
    const int i = index_of(def, it.id);
    if (i >= 0) it.shortcut = def.items[static_cast<std::size_t>(i)].shortcut;
  }
}

// 规范化：去重、清不合法快捷键、补全缺失项、保证关键项可见。
inline void normalize(Config& cfg) {
  // 1) 去重 + 逐项清理。
  std::vector<Item> out;
  out.reserve(cfg.items.size());
  bool seen[kItemCount] = {};
  for (Item it : cfg.items) {
    const int idv = static_cast<int>(it.id);
    if (idv < 0 || idv >= kItemCount) continue;
    if (seen[idv]) continue;
    seen[idv] = true;
    // 色板 / 线宽不持有快捷键。
    if (it.id == ItemId::Colors || it.id == ItemId::Thickness) it.shortcut = Chord{};
    // 保留键 / 非法 chord 一律清空（宁可没有，也不要一个按不出来的绑定）。
    if (it.shortcut.set() && (is_reserved_vk(it.shortcut.vk) || it.shortcut.vk <= 0)) {
      it.shortcut = Chord{};
    }
    out.push_back(it);
  }
  // 2) 补全缺失项（按出厂顺序追加到末尾）。
  const Config def = defaults();
  for (const Item& d : def.items) {
    if (!seen[static_cast<int>(d.id)]) out.push_back(d);
  }
  // 3) 安全阀：指针 / 复制 / 关闭 必须可见，避免用户把自己锁死。
  const auto force_visible = [&out](ItemId id) {
    for (Item& it : out) {
      if (it.id == id) it.visible = true;
    }
  };
  force_visible(ItemId::Pointer);
  force_visible(ItemId::Copy);
  force_visible(ItemId::Close);
  cfg.items = std::move(out);
}

inline Config from_json(const nlohmann::json& j) {
  Config cfg;
  if (!j.is_array()) {
    cfg = defaults();
    normalize(cfg);
    return cfg;
  }
  for (const auto& e : j) {
    if (!e.is_object()) continue;
    ItemId id;
    if (!item_from_key(e.value("id", std::string()), id)) continue;
    Item it;
    it.id = id;
    it.visible = e.value("visible", true);
    Chord sc;
    if (parse_chord(e.value("key", std::string()), sc)) {
      it.shortcut = sc;
    }
    cfg.items.push_back(it);
  }
  migrate_legacy_shortcuts(cfg);
  normalize(cfg);
  return cfg;
}

inline nlohmann::json to_json(const Config& cfg) {
  nlohmann::json arr = nlohmann::json::array();
  for (const Item& it : cfg.items) {
    nlohmann::json o;
    o["id"] = item_key(it.id);
    o["visible"] = it.visible;
    o["key"] = chord_to_key(it.shortcut);
    arr.push_back(std::move(o));
  }
  return arr;
}

inline bool has_conflict(const Config& cfg, ItemId changed, const Chord& chord) {
  if (!chord.set()) return false;
  for (const Item& it : cfg.items) {
    if (it.id == changed) continue;
    if (it.shortcut == chord) return true;
  }
  return false;
}

}  // namespace gui::shot_toolbar_config
