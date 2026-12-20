//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <filesystem>

#include <rime/algo/fs.h>
#include <rime/config/config_compiler.h>
#include <rime/config/config_types.h>
#include <rime/config/plugins.h>

namespace rime {

bool BuildInfoPlugin::ReviewCompileOutput(ConfigCompiler* /*compiler*/,
                                          an<ConfigResource> /*resource*/) {
  return true;
}

bool BuildInfoPlugin::ReviewLinkOutput(ConfigCompiler* compiler,
                                       an<ConfigResource> resource) {
  auto build_info = (*resource)["__build_info"];
  // 源文件可能来自之前的部署，只记录这次实际读取到的依赖。
  build_info = New<ConfigMap>();
  build_info["rime_version"] = RIME_VERSION;
  auto checksums = build_info["checksums"];
#ifndef RIME_NO_TIMESTAMP
  auto timestamps = build_info["timestamps"];
#endif
  compiler->EnumerateResources([&](an<ConfigResource> resource) {
    checksums[resource->resource_id] = resource->checksum;
#ifndef RIME_NO_TIMESTAMP
    if (!resource->loaded) {
      LOG(INFO) << "resource '" << resource->resource_id << "' not loaded.";
      timestamps[resource->resource_id] = 0;
      return;
    }
    const auto& file_path = resource->source_path;
    if (file_path.empty()) {
      LOG(WARNING) << "resource '" << resource->resource_id
                   << "' is not persisted.";
      timestamps[resource->resource_id] = 0;
      return;
    }
    // TODO: store as 64-bit number to avoid the year 2038 problem
    timestamps[resource->resource_id] =
        (int)filesystem::to_time_t(std::filesystem::last_write_time(file_path));
#endif
  });
  return true;
}

}  // namespace rime
