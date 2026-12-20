//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2013-10-17 GONG Chen <chen.sst@gmail.com>
//

#include <rime/common.h>
#include <rime/registry.h>
#include <rime_api.h>

// built-in components
#include <rime/config.h>
#include <rime/config/plugins.h>
#include <rime/live_config.h>
#include <rime/schema.h>
#include <rime/service.h>

using namespace rime;

namespace {

class DeployedConfigComponent
    : public ConfigComponent<ConfigLoader, DeployedConfigResourceProvider> {
 public:
  Config* Create(const string& file_name) override {
    if (auto* live = Service::instance().live_config()) {
      const auto id = resource_resolver_->ToResourceId(file_name);
      // 原 API 接受配置名和带 .yaml 的文件名。统一在解析名称后衔接首次发布，
      // 也覆盖 levers 直接读取配置的路径。已有会话继续使用各自固定的版本。
      if (!LiveConfigScope::Active() && !live->AwaitStartup(id))
        return nullptr;
      auto view = live->CreateView(id);
      if (view)
        return view.release();
      // 首次后台核对前和未列入当前快照的方案也不能共享可写句柄。
      auto data = ConfigLoader().LoadConfig(resource_resolver_.get(), id);
      return data ? new Config(data) : nullptr;
    }
    return ConfigComponentBase::Create(file_name);
  }
};

}  // namespace

static void rime_core_initialize() {
  LOG(INFO) << "registering core components.";
  Registry& r = Registry::instance();

  auto* config_builder =
      new ConfigComponent<ConfigBuilder>([&](ConfigBuilder* builder) {
        builder->InstallStandardPlugins();
        builder->InstallPlugin(new SaveOutputPlugin);
      });
  r.Register("config_builder", config_builder);

  auto* config_loader = new DeployedConfigComponent;
  r.Register("config", config_loader);
  r.Register("schema", new SchemaComponent(config_loader));

  auto* user_config =
      new ConfigComponent<ConfigLoader, UserConfigResourceProvider>(
          [](ConfigLoader* loader) { loader->set_auto_save(true); });
  r.Register("user_config", user_config);
}

static void rime_core_finalize() {
  // registered components have been automatically destroyed prior to this call
}

RIME_REGISTER_MODULE(core)
