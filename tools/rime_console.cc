//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-04-24 GONG Chen <chen.sst@gmail.com>
//
#include <cstring>
#include <iostream>

#include <rime/candidate.h>
#include <rime/common.h>
#include <rime/composition.h>
#include <rime/context.h>
#include <rime/key_event.h>
#include <rime/live_config.h>
#include <rime/menu.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime_api.h>
#include "codepage.h"
#include "console_session.h"

using namespace rime;

class RimeConsole {
 public:
  RimeConsole(RimeApi* api, RimeSessionId id, bool interactive)
      : api_(api), id_(id), interactive_(interactive) {}

  void PrintCommit() const {
    RIME_STRUCT(RimeCommit, commit);
    if (!api_->get_commit(id_, &commit))
      return;
    if (interactive_) {
      std::cout << "commit : [" << commit.text << "]" << std::endl;
    } else {
      std::cout << commit.text << std::endl;
    }
    api_->free_commit(&commit);
  }

  void PrintComposition(const Context* ctx, int page_size) {
    std::cout << "input  : [" << ctx->input() << "]" << std::endl;
    const Composition& comp = ctx->composition();
    if (comp.empty())
      return;
    std::cout << "comp.  : [" << comp.GetDebugText() << "]" << std::endl;
    const Segment& current(comp.back());
    if (!current.menu)
      return;
    int page_no = current.selected_index / page_size;
    the<Page> page(current.menu->CreatePage(page_size, page_no));
    if (!page)
      return;
    std::cout << "page_no: " << page_no << ", index: " << current.selected_index
              << std::endl;
    int i = 0;
    for (const an<Candidate>& cand : page->candidates) {
      std::cout << "cand. " << (++i % 10) << ": [";
      std::cout << cand->text();
      std::cout << "]";
      if (!cand->comment().empty())
        std::cout << "  " << cand->comment();
      std::cout << "  quality=" << cand->quality();
      std::cout << std::endl;
    }
  }

  void ProcessLine(const string& line) {
    KeySequence keys;
    if (!keys.Parse(line)) {
      LOG(ERROR) << "error parsing input: '" << line << "'";
      return;
    }
    for (const KeyEvent& key : keys) {
      api_->process_key(id_, key.keycode(), key.modifier());
      PrintCommit();
    }
    if (!interactive_) {
      if (api_->commit_composition(id_))
        PrintCommit();
      return;
    }
    // 与普通前端一样，先通过会话接口准备当前候选。调试输出还需要
    // 原始分段和质量，因此在该会话的版本下读取同一页。
    RIME_STRUCT(RimeContext, context);
    if (!api_->get_context(id_, &context))
      return;
    api_->free_context(&context);
    auto session = Service::instance().GetSession(id_);
    if (!session)
      return;
    LiveConfigScope scope(session->config_version());
    Context* ctx = session->context();
    if (!ctx || !ctx->IsComposing())
      return;
    PrintComposition(ctx, session->schema()->page_size());
  }

 private:
  RimeApi* api_;
  RimeSessionId id_;
  bool interactive_;
};

// program entry
int main(int argc, char* argv[]) {
  unsigned int codepage = SetConsoleOutputCodePage();
  auto* api = rime_get_api();
  RIME_STRUCT(RimeTraits, traits);
  traits.app_name = "rime.console";
  api->setup(&traits);
  std::cerr << "initializing...";
  api->initialize(&traits);
  auto id = CreateConsoleSession(api);
  if (!id) {
    std::cerr << "failure!" << std::endl;
    api->finalize();
    SetConsoleOutputCodePage(codepage);
    return 1;
  }
  std::cerr << "ready." << std::endl;

  // "-i" turns on interactive mode (no commit at the end of line)
  bool interactive = argc > 1 && !strcmp(argv[1], "-i");
  RimeConsole console(api, id, interactive);

  // process input
  string line;
  while (std::getline(std::cin, line)) {
    console.ProcessLine(line);
  }
  api->destroy_session(id);
  api->finalize();
  SetConsoleOutputCodePage(codepage);
  return 0;
}
