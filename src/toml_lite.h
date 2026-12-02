// 极简 TOML 编解码：只覆盖 hibernate-ctl 配置需要的子集（零第三方依赖）。
//
// 为什么不用完整 TOML 库：配置文件结构完全由本程序自己写（`config.toml`），
// 需要的是「写出去能被 TOML 解析器读懂、读回来不丢字段」，而不是兼容任意 TOML 文档。
// 引一个完整实现会带来单头几万行的编译成本，收益只有边缘语法。
//
// 支持的子集（第 0.5 版 TOML 规范的核心部分）：
//   - 顶层必须是 table；`key = <value>` 标量 / 标量数组
//   - `[a.b]` 表头（嵌套表）、`[[a.b]]` 表数组（对象数组）
//   - 值类型：bool / 整数（十进制，允许 `_` 分隔与 `+`/`-`）/ 浮点 / 基本字符串
//     `"..."`（含 `\" \\ \b \f \n \r \t \uXXXX \UXXXXXXXX`）/ 字面字符串 `'...'`
//     / 数组（可跨行）/ 内联表 `{ k = v }`
//   - `#` 注释、空行、键名前后的空白、点号分隔的键
// 不支持（遇到即报错，绝不静默吞掉）：多行字符串 `"""`、日期时间字面量（按裸字符串
// 原样保留）、数组内混排标量与表的异构数组。
//
// 与 JSON 的映射是本模块的既有约定：object -> table，object 数组 -> 表数组，
// 其余按字面量。空数组统一写成 `key = []`（TOML 无法表达「空表数组」）。
#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace toml_lite {

// 把 JSON 对象树序列化为 TOML 文本。
// 成功返回 true 并写 out；遇到不支持的节点返回 false 并写 *error（不抛异常）。
bool dump(const nlohmann::json& value, std::string& out, std::string* error);

// 解析 TOML 文本为 JSON 对象。失败返回 false 并写 *error（out 内容未定义，调用方应丢弃）。
bool parse(const std::string& text, nlohmann::json& out, std::string* error);

}  // namespace toml_lite
