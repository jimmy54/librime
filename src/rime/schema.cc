//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-05-08 GONG Chen <chen.sst@gmail.com>
//
#include <boost/algorithm/string.hpp>

#include <rime/schema.h>

namespace rime {

Schema::Schema() : schema_id_(".default") {
  config_.reset(Config::Require("config")->Create("default"));
  FetchUsefulConfigItems();
}

Schema::Schema(const string& schema_id) : schema_id_(schema_id) {
  config_.reset(boost::starts_with(schema_id_, ".")
                    ? Config::Require("config")->Create(schema_id.substr(1))
                    : Config::Require("schema")->Create(schema_id));
  FetchUsefulConfigItems();
}

void Schema::UpdatePageSize(int size) {
  // 动态模式下每个 Schema 有独立的 ConfigData。保留 Config 地址、选项和组件。
  if (size > 0 && size != page_size_ && config_ &&
      config_->SetInt("menu/page_size", size))
    page_size_ = size;
}

void Schema::FetchUsefulConfigItems() {
  if (!config_) {
    schema_name_ = schema_id_ + "?";
    return;
  }
  if (!config_->GetString("schema/name", &schema_name_)) {
    schema_name_ = schema_id_;
  }
  config_->GetInt("menu/page_size", &page_size_);
  if (page_size_ < 1) {
    page_size_ = 5;
  }
  config_->GetString("menu/alternative_select_keys", &select_keys_);
  if (an<ConfigList> labels =
          config_->GetList("menu/alternative_select_labels")) {
    select_labels_.reserve(labels->size());
    for (size_t i = 0; i < labels->size(); ++i) {
      an<ConfigValue> value = labels->GetValueAt(i);
      select_labels_.push_back(value ? value->str() : string());
    }
  }
  config_->GetBool("menu/page_down_cycle", &page_down_cycle_);
}

Config* SchemaComponent::Create(const string& schema_id) {
  return config_component_->Create(schema_id + ".schema");
}

}  // namespace rime
