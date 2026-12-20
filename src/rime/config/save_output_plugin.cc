//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <rime/config/config_compiler.h>
#include <rime/config/config_types.h>
#include <rime/config/plugins.h>
#include <rime/resource.h>
#include <rime/service.h>

namespace rime {

static const ResourceType kCompiledConfig = {"compiled_config", "", ".yaml"};

SaveOutputPlugin::SaveOutputPlugin()
    : resource_resolver_(
          Service::instance().CreateStagingResourceResolver(kCompiledConfig)) {}

SaveOutputPlugin::~SaveOutputPlugin() = default;

bool SaveOutputPlugin::ReviewCompileOutput(ConfigCompiler* /*compiler*/,
                                           an<ConfigResource> /*resource*/) {
  return true;
}

bool SaveOutputPlugin::ReviewLinkOutput(ConfigCompiler* compiler,
                                        an<ConfigResource> resource) {
  auto file_path = resource_resolver_->ResolvePath(resource->resource_id);
  if (resource->data->SaveToFileAtomic(file_path))
    return true;
  compiler->ReportError("无法写入配置 " + file_path.to_utf8_string());
  return false;
}

}  // namespace rime
