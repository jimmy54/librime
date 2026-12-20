//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <fstream>
#include <sstream>
#include <stdexcept>

#include <boost/property_tree/json_parser.hpp>
#include <opencc/Exception.hpp>

#include <rime/gear/opencc.h>
#include <rime/live_resources.h>

namespace rime {
namespace {

using Json = boost::property_tree::ptree;

// 配置中的分词和转换可以引用不同的词典，group 还可以嵌套。
void RewriteDictionary(Json& dict, const function<path(const path&)>& resolve) {
  if (dict.get<string>("type") == "group") {
    auto& members = dict.get_child("dicts");
    if (members.empty())
      throw std::runtime_error("OpenCC 词典组为空");
    for (auto& [key, member] : members) {
      if (!key.empty())
        throw std::runtime_error("OpenCC dicts 应为列表");
      RewriteDictionary(member, resolve);
    }
    return;
  }
  auto& file = dict.get_child("file");
  if (!file.empty() || file.data().empty() ||
      file.data().find('\0') != string::npos)
    throw std::runtime_error("OpenCC 词典路径无效");
  file.data() = resolve(path(file.data())).to_utf8_string();
}

string RewriteConfig(const path& file,
                     const function<path(const path&)>& resolve) {
  std::ifstream in(file.c_str(), std::ios::binary);
  Json config;
  boost::property_tree::read_json(in, config);
  RewriteDictionary(config.get_child("segmentation.dict"), resolve);
  auto& chain = config.get_child("conversion_chain");
  if (chain.empty())
    throw std::runtime_error("OpenCC 转换链为空");
  for (auto& [key, entry] : chain) {
    if (!key.empty())
      throw std::runtime_error("OpenCC conversion_chain 应为列表");
    RewriteDictionary(entry.get_child("dict"), resolve);
  }
  std::ostringstream out;
  boost::property_tree::write_json(out, config, false);
  return out.str();
}

}  // namespace

class LiveOpenccLoaderImpl : public LiveOpenccLoader {
 public:
  an<Opencc> Prepare(const path& source,
                     const path& output,
                     const function<path(const path&)>& capture) override {
    auto config = capture(source);
    if (config.empty())
      throw std::runtime_error("缺少 OpenCC 配置 " + source.to_utf8_string());
    // 落盘只记录私有文件名，便于目录封存改名和工作区迁移。
    path missing;
    auto json = RewriteConfig(config, [&](const path& name) {
      auto copy = capture(source.parent_path() / name);
#ifdef RIME_OPENCC_DICT_DIR
      if (copy.empty() && name.is_relative())
        copy = capture(path(RIME_OPENCC_DICT_DIR) / name);
#endif
      if (copy.empty() && missing.empty())
        missing = name;
      return copy.filename();
    });
    if (!missing.empty())
      throw std::runtime_error("缺少 OpenCC 词典 " + missing.to_utf8_string());
    std::ofstream out(output.c_str(), std::ios::binary);
    out << json;
    out.close();
    if (!out.good())
      throw std::runtime_error("无法写入 OpenCC 配置 " +
                               output.to_utf8_string());
    return Load(output);
  }

  an<Opencc> Load(const path& config) override {
    string json;
    if (config.is_absolute()) {
      // OpenCC 会先查找进程当前目录中的相对文件。仅在内存中展开绝对路径，
      // 确保首次加载和重启恢复都只使用本版已校验的文件。
      json = RewriteConfig(config, [&](const path& name) -> path {
        if (name.has_parent_path() || name == "." || name == "..")
          throw std::runtime_error("OpenCC 缓存词典路径无效");
        const path file = config.parent_path() / name;
        if (!std::filesystem::is_regular_file(file) ||
            !std::filesystem::file_size(file))
          throw std::runtime_error("OpenCC 词典缺失或为空 " +
                                   file.to_utf8_string());
        return file;
      });
    }
    auto converter = New<Opencc>(config);
    try {
      converter->Load(json);
    } catch (const opencc::Exception& e) {
      // OpenCC 1.x 的异常不继承 std::exception。
      throw std::runtime_error(string("无法加载 OpenCC 配置 ") +
                               config.to_utf8_string() + " " + e.what());
    } catch (...) {
      throw std::runtime_error("无法加载 OpenCC 配置 " +
                               config.to_utf8_string());
    }
    return converter;
  }
};

LiveOpenccLoader* CreateLiveOpenccLoader() {
  return new LiveOpenccLoaderImpl;
}

}  // namespace rime
