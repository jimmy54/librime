//
// Copyright RIME Developers
// Distributed under the BSD License
//

#include <rime/common.h>
#include <rime/translation.h>

namespace rime {

class Candidate;
class Grammar;
class Phrase;

class ContextualTranslation : public PrefetchTranslation {
 public:
  ContextualTranslation(an<Translation> translation,
                        string input,
                        string preceding_text,
                        Grammar* grammar,
                        bool group_by_type = true)
      : PrefetchTranslation(translation),
        input_(input),
        preceding_text_(preceding_text),
        grammar_(grammar),
        group_by_type_(group_by_type) {}

 protected:
  bool Replenish() override;

 private:
  an<Phrase> Evaluate(an<Phrase> phrase);
  void AppendToCache(vector<of<Phrase>>& queue);

  string input_;
  string preceding_text_;
  Grammar* grammar_;
  bool first_batch_ = true;
  bool group_by_type_;  // whether to group candidates by type
};

}  // namespace rime
