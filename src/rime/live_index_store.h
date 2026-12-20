//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_LIVE_INDEX_STORE_H_
#define RIME_LIVE_INDEX_STORE_H_

#include <boost/interprocess/sync/file_lock.hpp>

#include <rime/live_index.h>
#include <rime/resource.h>

namespace rime {

class Config;
class ConfigItem;
class ConfigMap;
class Deployer;

// 只把编译 Prism 实际使用的拼写规则纳入键，排除菜单和构建时间。
string LiveSpellingKey(Config& config);

struct IndexSchema {
  an<ConfigItem> tree;
  string baseline_spelling;
};
using IndexSchemas = map<string, IndexSchema>;

struct IndexFile {
  path file;
  string digest;
  string key;
  uint32_t dict_checksum = 0;
  size_t syllables = 0;
};

struct LiveIndexSet {
  map<string, IndexFile> files;
  map<string, set<string>> dependencies;
  map<string, string> inputs;
  string recipe;

  bool ChangedFor(const LiveIndexSet* previous, const string& schema) const;
  an<ConfigMap> Manifest() const;
};

using IndexVersion = an<const LiveIndexSet>;

class LiveIndexStore {
 public:
  explicit LiveIndexStore(const Deployer& deployer);
  bool enabled() const { return compiler_ != nullptr; }
  bool Changed(const function<string(const path&)>& checksum);
  const map<string, string>& observed() const { return observed_; }
  void WatchAdditional(const map<string, string>& inputs) {
    observed_.insert(inputs.begin(), inputs.end());
  }
  void Invalidate();
  void DiscardPending();
  bool has_pending() const { return !pending_.empty(); }
  IndexVersion Prepare(const IndexSchemas& schemas,
                       const IndexVersion& previous,
                       bool without_baseline,
                       const function<bool()>& cancelled);
  IndexVersion Restore(const IndexSchemas& schemas,
                       const an<ConfigMap>& manifest);
  void Collect(const IndexVersion& current, const IndexVersion& previous);

 private:
  path directory_;
  path pending_;
  boost::interprocess::file_lock writer_;
  bool first_check_ = true;
  FallbackResourceResolver source_;
  FallbackResourceResolver binary_;
  LiveIndexCompiler* compiler_;
  map<string, string> observed_;
  vector<weak<const LiveIndexSet>> readers_;
  weak<const LiveIndexSet> prepared_;
};

}  // namespace rime

#endif  // RIME_LIVE_INDEX_STORE_H_
