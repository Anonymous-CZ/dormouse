#pragma once
#include "automation_pipeline_math.h"
#include "nlohmann/json.hpp"
namespace automation_pipeline {
struct Store { std::vector<Pipeline> pipelines; };
nlohmann::json to_json(const Store& store);
Store from_json(const nlohmann::json& value);
Store read_settings(const nlohmann::json& settings);
void write_settings(nlohmann::json& settings, const Store& store);
}
