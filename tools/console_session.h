//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_CONSOLE_SESSION_H_
#define RIME_CONSOLE_SESSION_H_

#include <cstdio>

#include <rime_api.h>

inline RimeSessionId CreateConsoleSession(RimeApi* api) {
#if defined(RIME_LIVE_CONFIG_DISABLED) && !defined(RIME_NO_THREADING)
  if (RIME_API_AVAILABLE(api, get_live_config_status)) {
    auto id = api->create_session();
    // 打印 ready 前确认真实方案可用。首次构建失败时只读取一次诊断信息。
    RIME_STRUCT(RimeStatus, current);
    if (id && api->get_status(id, &current)) {
      api->free_status(&current);
      return id;
    }
    if (id)
      api->destroy_session(id);
    RIME_STRUCT(RimeLiveConfigStatus, status);
    if (api->get_live_config_status(&status) && status.error[0])
      std::fprintf(stderr, "%s\n", status.error);
    return 0;
  }
#endif
  // 旧版接口或禁用线程的构建仍需显式维护。
  if (api->start_maintenance(True))
    api->join_maintenance_thread();
  return api->create_session();
}

#endif  // RIME_CONSOLE_SESSION_H_
