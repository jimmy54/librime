//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_LIVE_RESOURCE_STORE_H_
#define RIME_LIVE_RESOURCE_STORE_H_

#include <rime/live_index_store.h>
#include <rime/live_resources.h>

namespace rime {

// 独立的只读资源以目录为单位封存。可写用户库只检查绑定，不复制数据库。
struct LiveResource {
  path file;
  an<Opencc> converter;
  an<Db> table;
  map<path, string> inputs;
  map<string, string> files;
};

struct LiveResourceSet {
  map<string, an<const LiveResource>> entries;
  map<string, set<string>> dependencies;

  bool ChangedFor(const LiveResourceSet* previous, const string& schema) const;
  an<ConfigMap> Manifest() const;
};

using ResourceVersion = an<const LiveResourceSet>;

class LiveResourceStore {
 public:
  explicit LiveResourceStore(const Deployer& deployer);
  ResourceVersion Prepare(const IndexSchemas& schemas,
                          const ResourceVersion& previous);
  ResourceVersion Restore(const IndexSchemas& schemas,
                          const an<ConfigMap>& manifest);
  bool Changed(const function<string(const path&)>& checksum);
  void Collect(const ResourceVersion& previous);
  void DiscardPending();
  void Invalidate() { observed_.clear(); }
  const map<path, string>& observed() const { return observed_; }
  void WatchAdditional(const map<path, string>& inputs) {
    observed_.insert(inputs.begin(), inputs.end());
  }

 private:
  void Plan(const IndexSchemas& schemas, LiveResourceSet& result);
  an<const LiveResource> PrepareOne(const string& key,
                                    an<const LiveResource> old);
  void Load(LiveResource& resource, const string& key);
  path user_;
  path shared_;
  path directory_;
  set<string> backends_;
  LiveIndexCompiler* compiler_;
  LiveOpenccLoader* opencc_;
  LiveGrammarValidator* grammar_;
  map<path, string> observed_;
  vector<ResourceVersion> versions_;
  vector<path> pending_;
};

}  // namespace rime
#endif  // RIME_LIVE_RESOURCE_STORE_H_
