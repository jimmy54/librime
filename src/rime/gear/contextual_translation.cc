#include <algorithm>
#include <iterator>
#include <rime/gear/contextual_translation.h>
#include <rime/gear/grammar.h>
#include <rime/gear/translator_commons.h>

namespace rime {

const int kContextualSearchLimit = 32;

// 只让首组用户词与紧邻的系统词首选竞争，不打散其余候选。
static void PromoteContextMatch(CandidateQueue& cache, const Phrase* match) {
  auto it = cache.begin();
  for (; it != cache.end() && (*it)->type() == "user_phrase"; ++it) {
    auto user = As<Phrase>(*it);
    if (user->start() != match->start() || user->end() != match->end() ||
        !user->is_exact_match() || user->entry().quality_len != match->end() ||
        user->code() != match->code() || user->weight() >= match->weight())
      return;
  }
  if (it != cache.end() && it->get() == match)
    cache.splice(cache.begin(), cache, it);
}

bool ContextualTranslation::Replenish() {
  bool can_promote = group_by_type_ && first_batch_;
  first_batch_ = false;
  const Phrase* match = nullptr;
  vector<of<Phrase>> queue;
  size_t end_pos = 0;
  std::string last_type;
  while (!translation_->exhausted() &&
         cache_.size() + queue.size() < kContextualSearchLimit) {
    auto cand = translation_->Peek();
    DLOG(INFO) << cand->text() << " cache/queue: " << cache_.size() << "/"
               << queue.size();
    if (cand->type() == "phrase" || cand->type() == "user_phrase" ||
        cand->type() == "table" || cand->type() == "user_table" ||
        cand->type() == "completion") {
      // Group by end position and optionally by type
      if (end_pos != cand->end() ||
          (group_by_type_ && last_type != cand->type())) {
        end_pos = cand->end();
        last_type = cand->type();
        AppendToCache(queue);
      }
      auto phrase = As<Phrase>(cand);
      const double original = phrase->weight();
      queue.push_back(Evaluate(phrase));
      // 复用已有的模型评分。仅在用户词未获正向加分时考虑同码全拼单音节。
      if (can_promote && phrase->weight() > original) {
        if (cand->type() == "user_phrase" && cache_.empty()) {
          can_promote = false;
        } else if (cand->type() == "phrase" && !cache_.empty() &&
                   cache_.front()->type() == "user_phrase" &&
                   phrase->start() == 0 && phrase->end() == input_.size() &&
                   phrase->entry().quality_len == input_.size() &&
                   phrase->code().size() == 1 && phrase->is_exact_match() &&
                   (!match || phrase->weight() > match->weight())) {
          match = phrase.get();
        }
      }
    } else {
      AppendToCache(queue);
      cache_.push_back(cand);
    }
    if (!translation_->Next()) {
      break;
    }
  }
  AppendToCache(queue);
  if (match)
    PromoteContextMatch(cache_, match);
  return !cache_.empty();
}

an<Phrase> ContextualTranslation::Evaluate(an<Phrase> phrase) {
  bool is_rear = phrase->end() == input_.length();
  double weight = Grammar::Evaluate(preceding_text_, phrase->text(),
                                    phrase->weight(), is_rear, grammar_);
  phrase->set_weight(weight);
  DLOG(INFO) << "contextual suggestion: " << phrase->text()
             << " weight: " << phrase->weight();
  return phrase;
}

static bool compare_by_weight_desc(const an<Phrase>& a, const an<Phrase>& b) {
  return a->weight() > b->weight();
}

void ContextualTranslation::AppendToCache(vector<of<Phrase>>& queue) {
  if (queue.empty())
    return;
  DLOG(INFO) << "appending to cache " << queue.size() << " candidates.";
  std::sort(queue.begin(), queue.end(), compare_by_weight_desc);
  std::copy(queue.begin(), queue.end(), std::back_inserter(cache_));
  queue.clear();
}

}  // namespace rime
