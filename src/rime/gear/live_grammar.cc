//
// Copyright RIME Developers
// Distributed under the BSD License
//
#include <darts.h>

#include <cstring>

#include <rime/dict/mapped_file.h>
#include <rime/live_resources.h>

namespace rime {
namespace {

// Octagram 的 Rime::Grammar/1.0 文件头。指针以自身为原点定位双数组。
struct GramHeader {
  char format[32];
  uint32_t checksum;
  uint32_t units;
  OffsetPtr<char> image;
};

class GramImage : private MappedFile {
 public:
  explicit GramImage(const path& file) : MappedFile(file) {}

  bool Validate() {
    if (!OpenReadOnly())
      return false;
    const auto* header = Find<GramHeader>(0);
    constexpr char format[] = "Rime::Grammar/1.0";
    using Unit = Darts::Details::DoubleArrayUnit;
    if (!header || std::memcmp(header->format, format, sizeof(format)) ||
        !header->units || header->units % 256 ||
        header->units > (file_size() - sizeof(GramHeader)) / sizeof(Unit) ||
        !Contains(header->image, header->units * sizeof(Unit)))
      return false;
    const auto* start = header->image.get();
    if (start < address() + sizeof(GramHeader) ||
        reinterpret_cast<uintptr_t>(start) % alignof(Unit))
      return false;
    const auto* units = reinterpret_cast<const Unit*>(start);
    if (units[0].label() != 0 || units[0].has_leaf())
      return false;

    // Darts 的跳转为 base 异或一个输入字节，基址必须落在完整的 256 单元块内。
    // 带分值的图可共享相同后缀，不能像拼写索引那样要求每个叶子只访问一次。
    bool has_value = false;
    for (size_t i = 0; i < header->units; ++i) {
      if (units[i].label() > 255)
        continue;
      const size_t base = i ^ units[i].offset();
      if (base >= header->units)
        return false;
      if (units[i].has_leaf()) {
        if (units[base].label() <= 255)
          return false;
        has_value = true;
      }
    }
    return has_value;
  }
};

class OctagramValidator final : public LiveGrammarValidator {
 public:
  bool Validate(const path& file) override {
    return GramImage(file).Validate();
  }
};

}  // namespace

LiveGrammarValidator* CreateLiveGrammarValidator() {
  return new OctagramValidator;
}

}  // namespace rime
