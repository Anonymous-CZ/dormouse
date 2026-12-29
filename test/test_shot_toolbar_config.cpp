// 单元测试：截图工具栏可配置模型（gui/shot_toolbar_config.h，3.42.0）。
//
// 这些断言防的症状：
//   · 配置往返丢项 / 丢顺序 —— 用户排好的按钮重启后又乱回去；
//   · 未知 id 未丢弃 —— 配置文件里一个手改错的键把整条工具栏打乱；
//   · 快捷键重复未检出 —— 两个按钮抢同一个键，按下后永远只触发其中一个；
//   · 保留键被分配 —— Esc/Enter 被抢走，取消/确认失效且极难自查；
//   · 用户把指针/复制/关闭全隐藏后锁死自己。
#include <cstdio>
#include <string>

#include "gui/shot_toolbar_config.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

namespace tc = gui::shot_toolbar_config;
using tc::BarScope;
using tc::Chord;
using tc::Config;
using tc::ItemId;

void test_defaults() {
  const Config c = tc::defaults();
  CHECK(static_cast<int>(c.items.size()) == tc::kItemCount, "默认配置包含全部可配项");
  CHECK(c.items.front().id == ItemId::Pointer, "最左是意图为指针/移动");
  CHECK(tc::index_of(c, ItemId::Colors) > tc::index_of(c, ItemId::Lens),
        "色板排在工具之后");
  // 默认前 9 个工具 Ctrl+1..9（按可见顺序）、动作 Ctrl+字母。
  const int rect = tc::index_of(c, ItemId::Rect);
  CHECK((rect >= 0 && c.items[rect].shortcut.vk == '2' &&
         c.items[rect].shortcut.mods == hotkey_math::kModCtrl),
        "矩形默认 Ctrl+2（可见顺序第 2 个）");
  const int copy = tc::index_of(c, ItemId::Copy);
  CHECK((copy >= 0 && c.items[copy].shortcut.vk == 'C' &&
         c.items[copy].shortcut.mods == hotkey_math::kModCtrl),
        "复制默认 Ctrl+C");
  const int colors = tc::index_of(c, ItemId::Colors);
  CHECK((colors >= 0 && !c.items[colors].shortcut.set()), "色板整块没有单一快捷键");
}

void test_roundtrip() {
  Config c = tc::defaults();
  // 制造一个自定义：隐藏椭圆、把矩形改成 Ctrl+Shift+R、把复制移到倒数第二。
  c.items[tc::index_of(c, ItemId::Ellipse)].visible = false;
  c.items[tc::index_of(c, ItemId::Rect)].shortcut =
      Chord{hotkey_math::kModCtrl | hotkey_math::kModShift, 'R'};
  const nlohmann::json j = tc::to_json(c);
  const Config back = tc::from_json(j);
  CHECK(back.items.size() == c.items.size(), "往返后项数不变");
  CHECK(!back.items[tc::index_of(back, ItemId::Ellipse)].visible, "往返保留隐藏状态");
  const int rect = tc::index_of(back, ItemId::Rect);
  CHECK((rect >= 0 && back.items[rect].shortcut.vk == 'R' &&
         (back.items[rect].shortcut.mods & hotkey_math::kModCtrl) &&
         (back.items[rect].shortcut.mods & hotkey_math::kModShift)),
        "往返保留自定义快捷键");
  // 顺序一致。
  bool same_order = back.items.size() == c.items.size();
  for (std::size_t i = 0; same_order && i < c.items.size(); ++i) {
    same_order = back.items[i].id == c.items[i].id;
  }
  CHECK(same_order, "往返保留按钮顺序");
}

void test_migrate_legacy() {
  // 3.42.0 的旧配置里工具都是裸字母；升级后应自动迁移成 Ctrl+1..9（用户自改过的除外）。
  // 防的症状：老用户升级后设置页还是字母、Ctrl+1..9 形同虚设（用户实测反馈）。
  nlohmann::json j = nlohmann::json::array();
  j.push_back({{"id", "pointer"}, {"visible", true}, {"key", "v"}});
  j.push_back({{"id", "rect"}, {"visible", true}, {"key", "r"}});
  j.push_back({{"id", "arrow"}, {"visible", true}, {"key", "a"}});
  j.push_back({{"id", "pen"}, {"visible", true}, {"key", "ctrl+shift+p"}});  // 用户自定义
  const Config c = tc::from_json(j);
  const auto chk = [&c](ItemId id, int vk, uint8_t mods, const char* name) {
    const int i = tc::index_of(c, id);
    CHECK(i >= 0 && c.items[i].shortcut.vk == vk && c.items[i].shortcut.mods == mods, name);
  };
  chk(ItemId::Pointer, '1', hotkey_math::kModCtrl, "旧裸键 V 迁移为 Ctrl+1");
  chk(ItemId::Rect, '2', hotkey_math::kModCtrl, "旧裸键 R 迁移为 Ctrl+2");
  chk(ItemId::Arrow, '3', hotkey_math::kModCtrl, "旧裸键 A 迁移为 Ctrl+3");
  chk(ItemId::Pen, 'P', static_cast<uint8_t>(hotkey_math::kModCtrl | hotkey_math::kModShift),
      "用户自定义的 Ctrl+Shift+P 不被迁移覆盖");
}

void test_tolerant_parse() {
  // 未知 id、缺项、重复项、坏快捷键都要被容忍。
  nlohmann::json j = nlohmann::json::array();
  j.push_back({{"id", "rect"}, {"visible", false}, {"key", "ctrl+shift+r"}});
  j.push_back({{"id", "not_a_real_item"}, {"visible", true}, {"key", ""}});
  j.push_back({{"id", "rect"}, {"visible", true}, {"key", ""}});           // 重复
  j.push_back({{"id", "copy"}, {"visible", true}, {"key", "escape"}});     // 保留键
  const Config c = tc::from_json(j);
  CHECK(c.items.size() == static_cast<std::size_t>(tc::kItemCount),
        "未知 id 被丢弃且缺失项被补全");
  CHECK(tc::index_of(c, ItemId::Undo) >= 0, "缺失的撤销项被补回来");
  // rect 的重复项只保留先出现者（visible=false）。
  CHECK(!c.items[tc::index_of(c, ItemId::Rect)].visible, "重复项保留先出现者");
  // copy 的保留键被清空。
  CHECK(!c.items[tc::index_of(c, ItemId::Copy)].shortcut.set(), "保留键不落到配置里");
}

void test_safety_valve() {
  nlohmann::json j = nlohmann::json::array();
  for (int i = 0; i < tc::kItemCount; ++i) {
    const ItemId id = static_cast<ItemId>(i);
    j.push_back({{"id", tc::item_key(id)}, {"visible", false}, {"key", ""}});
  }
  const Config c = tc::from_json(j);
  CHECK(c.items[tc::index_of(c, ItemId::Pointer)].visible, "指针强制可见（防锁死）");
  CHECK(c.items[tc::index_of(c, ItemId::Copy)].visible, "复制强制可见（防锁死）");
  CHECK(c.items[tc::index_of(c, ItemId::Close)].visible, "关闭强制可见（防锁死）");
}

void test_chord() {
  Chord c;
  CHECK(tc::parse_chord("ctrl+shift+r", c) && c.set() && c.vk == 'R' &&
            (c.mods & hotkey_math::kModCtrl) && (c.mods & hotkey_math::kModShift),
        "解析组合键");
  CHECK(tc::chord_to_key(c) == "ctrl+shift+r", "组合键规范串");
  CHECK(tc::chord_label(c) == "Ctrl+Shift+R", "组合键中文文案");

  Chord bare;
  CHECK(tc::parse_chord("r", bare) && bare.vk == 'R' && bare.mods == 0, "裸键可解析（覆盖层用）");
  CHECK(tc::chord_label(bare) == "R", "裸键文案大写");

  Chord empty;
  CHECK(tc::parse_chord("", empty) && !empty.set(), "空串=未设置");
  CHECK(tc::parse_chord("none", empty) && !empty.set(), "none=未设置");

  Chord bad;
  CHECK(!tc::parse_chord("escape", bad), "保留键 Esc 不可分配");
  CHECK(!tc::parse_chord("ctrl+", bad), "悬空加号非法");
  CHECK(!tc::parse_chord("ctrl", bad), "只有修饰键不合法");
}

void test_applicability() {
  CHECK(!tc::is_applicable(ItemId::Clear, BarScope::Overlay), "普通截图没有清空按钮");
  CHECK(tc::is_applicable(ItemId::Clear, BarScope::Scroll), "长截图有清空按钮");
  CHECK(tc::is_applicable(ItemId::Clear, BarScope::PinEdit), "贴图编辑有清空按钮");
  CHECK(!tc::is_applicable(ItemId::Pin, BarScope::PinEdit), "贴图编辑里没有贴图按钮");
  CHECK(tc::is_applicable(ItemId::Pin, BarScope::Overlay), "普通截图有贴图按钮");
  CHECK(tc::is_applicable(ItemId::Rect, BarScope::PinEdit), "贴图编辑可画矩形");
}

void test_conflict() {
  Config c = tc::defaults();
  // 把矩形改成和椭圆一样的裸键 E（默认椭圆就是 E）。
  const Chord e = c.items[tc::index_of(c, ItemId::Ellipse)].shortcut;
  CHECK(tc::has_conflict(c, ItemId::Rect, e), "重复快捷键被检出");
  CHECK(!tc::has_conflict(c, ItemId::Rect, Chord{}), "空快捷键不算冲突");
}

void test_reserved() {
  CHECK(tc::is_reserved_vk(hotkey_math::kVkEscape), "Esc 保留");
  CHECK(tc::is_reserved_vk(hotkey_math::kVkEnter), "Enter 保留");
  CHECK(tc::is_reserved_vk(0xDB) && tc::is_reserved_vk(0xDD), "[ ] 保留");
  CHECK(!tc::is_reserved_vk('R'), "字母 R 可分配");
}

}  // namespace

int main() {
  test_defaults();
  test_migrate_legacy();
  test_roundtrip();
  test_tolerant_parse();
  test_safety_valve();
  test_chord();
  test_applicability();
  test_conflict();
  test_reserved();

  if (g_fail != 0) {
    std::printf("\n%d check(s) FAILED\n", g_fail);
    return 1;
  }
  std::printf("\nall checks passed\n");
  return 0;
}
