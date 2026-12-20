//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_LIVE_CONFIG_VALIDATION_H_
#define RIME_LIVE_CONFIG_VALIDATION_H_

#include <rime/common.h>
#include <rime_api.h>

namespace rime {

class Config;
class ConfigItem;

struct LiveDictionaryBinding {
  string name_space;
  string dictionary;
  string prism;
  vector<string> packs;
  bool primary = false;
};

vector<LiveDictionaryBinding> LiveDictionaryBindings(Config& config,
                                                     bool compiling = false);

struct LiveResourceBindings {
  set<string> opencc;
  string grammar;
  set<pair<string, string>> databases;  // 后端、词库名
};

LiveResourceBindings ReadLiveResources(Config& config);

// 复用引擎的条件语法，只解析组件名称和条件，不创建组件或访问注册表。
bool ParseLiveComponentSpec(const an<ConfigItem>& item, string* prescription);

// 只返回已绑定组件运行所需的索引文件名，不打开词典或加载组件。
RIME_DLL set<string> RequiredLiveIndexes(Config& config);

// 无部署基线时检查完整源配置，允许它声明初始资源和组件。
bool ValidateSourceConfig(const string& id, Config& candidate, string* error);

// 未装载词典编译模块时不放行需要生成新索引的配置。
RIME_DLL bool ValidateLiveConfig(const string& id,
                                 Config& base,
                                 Config& candidate,
                                 string* error,
                                 bool compile_indexes = false);

}  // namespace rime
#endif  // RIME_LIVE_CONFIG_VALIDATION_H_
