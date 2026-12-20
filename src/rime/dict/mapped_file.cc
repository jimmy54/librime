//
// Copyright RIME Developers
// Distributed under the BSD License
//
// register components
//
// 2011-06-30 GONG Chen <chen.sst@gmail.com>
//
#include <cmath>
#include <filesystem>
#include <fstream>
#include <locale>
#include <memory>
#include <sstream>

#include <boost/interprocess/file_mapping.hpp>
#include <boost/interprocess/mapped_region.hpp>

#include <rime/dict/mapped_file.h>

namespace rime {

class MappedFileImpl {
 public:
  enum OpenMode {
    kOpenReadOnly,
    kOpenReadWrite,
  };

  MappedFileImpl(const path& file_path, OpenMode mode) {
    boost::interprocess::mode_t file_mapping_mode =
        (mode == kOpenReadOnly) ? boost::interprocess::read_only
                                : boost::interprocess::read_write;
    file_ = std::make_unique<boost::interprocess::file_mapping>(
        file_path.c_str(), file_mapping_mode);
    region_ = std::make_unique<boost::interprocess::mapped_region>(
        *file_, file_mapping_mode);
  }
  ~MappedFileImpl() {
    region_.reset();
    file_.reset();
  }
  bool Flush() { return region_->flush(0, 0, false); }
  void* get_address() const { return region_->get_address(); }
  size_t get_size() const { return region_->get_size(); }

 private:
  the<boost::interprocess::file_mapping> file_;
  the<boost::interprocess::mapped_region> region_;
};

MappedFile::MappedFile(const path& file_path) : file_path_(file_path) {}

MappedFile::~MappedFile() {
  if (file_) {
    file_.reset();
  }
}

bool MappedFile::Create(size_t capacity) {
  Close();
  if (!capacity ||
      (Exists() &&
       (!std::filesystem::is_regular_file(file_path_) || !Remove())))
    return false;
  std::ofstream out(file_path_.c_str(), std::ios::binary);
  out.close();
  return out.good() && Resize(capacity) && OpenReadWrite();
}

static the<MappedFileImpl> OpenMapping(const path& file_path,
                                       MappedFileImpl::OpenMode mode) {
  try {
    return std::make_unique<MappedFileImpl>(file_path, mode);
  } catch (const boost::interprocess::interprocess_exception& ex) {
    LOG(ERROR) << "映射文件失败 " << file_path << " " << ex.what();
    return nullptr;
  }
}

bool MappedFile::OpenReadOnly() {
  file_ = OpenMapping(file_path_, MappedFileImpl::kOpenReadOnly);
  size_ = file_ ? file_->get_size() : 0;
  if (!size_)
    Close();
  return size_ != 0;
}

bool MappedFile::OpenReadWrite() {
  file_ = OpenMapping(file_path_, MappedFileImpl::kOpenReadWrite);
  size_ = 0;
  return bool(file_);
}

void MappedFile::Close() {
  if (file_) {
    file_.reset();
    size_ = 0;
  }
}

bool MappedFile::Exists() const {
  return std::filesystem::exists(file_path_);
}

bool MappedFile::IsOpen() const {
  return bool(file_);
}

bool MappedFile::Flush() {
  if (!file_)
    return false;
  return file_->Flush();
}

bool MappedFile::ShrinkToFit() {
  if (!Flush())
    return false;
  LOG(INFO) << "shrinking file to fit data size. capacity: " << capacity();
  return Resize(size_);
}

bool MappedFile::Remove() {
  if (IsOpen())
    Close();
  return boost::interprocess::file_mapping::remove(file_path_.c_str());
}

bool MappedFile::Resize(size_t capacity) {
  LOG(INFO) << "resize file to: " << capacity;
  if (IsOpen())
    Close();
  std::error_code ec;
  auto current = std::filesystem::file_size(file_path_, ec);
  if (ec)
    return false;
  if (capacity <= current) {
    std::filesystem::resize_file(file_path_, capacity, ec);
    return !ec;
  }
  // 仅 seek 到文件末尾会产生稀疏文件，磁盘满时首次写映射页可能触发 SIGBUS。
  // 在映射前实际写入新增空间，让容量不足成为可恢复的构建错误。
  static const char zeros[65536] = {};
  std::ofstream out(file_path_.c_str(), std::ios::binary | std::ios::app);
  while (current < capacity && out) {
    size_t chunk = (std::min)(sizeof(zeros), capacity - size_t(current));
    out.write(zeros, chunk);
    current += chunk;
  }
  out.close();
  return out.good();
}

String* MappedFile::CreateString(const string& str) {
  String* ret = Allocate<String>();
  if (ret && !str.empty()) {
    CopyString(str, ret);
  }
  return ret;
}

bool MappedFile::CopyString(const string& src, String* dest) {
  if (!dest)
    return false;
  size_t size = src.length() + 1;
  char* ptr = Allocate<char>(size);
  if (!ptr)
    return false;
  std::strncpy(ptr, src.c_str(), size);
  dest->data = ptr;
  return true;
}

size_t MappedFile::capacity() const {
  return file_->get_size();
}

char* MappedFile::address() const {
  return reinterpret_cast<char*>(file_->get_address());
}

bool MappedFile::ContainsString(const String& str) const {
  if (!str.data)
    return true;
  if (!Contains(str.data))
    return false;
  const auto* begin = str.data.get();
  return std::memchr(begin, 0, size_ - (begin - address())) != nullptr;
}

double MappedFile::ReadFormat(const char* format,
                              size_t size,
                              const char* prefix) {
  const auto prefix_size = std::strlen(prefix);
  if (prefix_size >= size || std::memcmp(format, prefix, prefix_size) != 0 ||
      !std::memchr(format, 0, size))
    return 0;
  // 二进制格式版本始终使用小数点，与宿主进程的数字区域设置无关。
  std::istringstream input(format + prefix_size);
  input.imbue(std::locale::classic());
  double version;
  if (!(input >> std::noskipws >> version) || !input.eof() ||
      !std::isfinite(version))
    return 0;
  return version;
}

}  // namespace rime
