//
// Copyright RIME Developers
// Distributed under the BSD License
//
// 2011-06-27 GONG Chen <chen.sst@gmail.com>
//
#ifndef RIME_MAPPED_FILE_H_
#define RIME_MAPPED_FILE_H_

#include <stdint.h>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>

#include <rime/common.h>
#include <rime_api.h>

namespace rime {

// basic data structure

// Limitation: cannot point to itself (zero is used to represent NULL pointer)
template <class T = char, class Offset = int32_t>
class OffsetPtr {
 public:
  OffsetPtr() = default;
  OffsetPtr(Offset offset) : offset_(offset) {}
  OffsetPtr(const T* ptr) : OffsetPtr(to_offset(ptr)) {}
  OffsetPtr(const OffsetPtr<T>& ptr) : OffsetPtr(ptr.get()) {}
  OffsetPtr<T>& operator=(const OffsetPtr<T>& ptr) {
    offset_ = to_offset(ptr.get());
    return *this;
  }
  OffsetPtr<T>& operator=(const T* ptr) {
    offset_ = to_offset(ptr);
    return *this;
  }
  operator bool() const { return !!offset_; }
  T* operator->() const { return get(); }
  T& operator*() const { return *get(); }
  T& operator[](size_t index) const { return *(get() + index); }
  T* get() const {
    if (!offset_)
      return nullptr;
    return reinterpret_cast<T*>((char*)&offset_ + offset_);
  }

 private:
  friend class MappedFile;
  Offset to_offset(const T* ptr) const {
    return ptr ? (char*)ptr - (char*)(&offset_) : 0;
  }
  Offset offset_ = 0;
};

struct String {
  OffsetPtr<char> data;
  const char* c_str() const { return data.get(); }
  size_t length() const { return c_str() ? strlen(c_str()) : 0; }
  bool empty() const { return !data || !data[0]; }
};

template <class T, class Size = uint32_t>
struct Array {
  Size size;
  T at[1];
  T* begin() { return &at[0]; }
  T* end() { return &at[0] + size; }
  const T* begin() const { return &at[0]; }
  const T* end() const { return &at[0] + size; }
};

template <class T, class Size = uint32_t>
struct List {
  Size size;
  OffsetPtr<T> at;
  T* begin() { return &at[0]; }
  T* end() { return &at[0] + size; }
  const T* begin() const { return &at[0]; }
  const T* end() const { return &at[0] + size; }
};

// MappedFile class definition

class MappedFileImpl;

class RIME_DLL MappedFile {
 protected:
  explicit MappedFile(const path& file_path);
  virtual ~MappedFile();

  bool Create(size_t capacity);
  bool OpenReadOnly();
  bool OpenReadWrite();
  bool Flush();
  bool Resize(size_t capacity);
  bool ShrinkToFit();

  template <class T>
  T* Allocate(size_t count = 1);

  char* AllocateAlignedBytes(size_t num_bytes, size_t alignment);

  template <class T>
  Array<T>* CreateArray(size_t array_size);

  String* CreateString(const string& str);
  bool CopyString(const string& src, String* dest);

  size_t capacity() const;
  char* address() const;

  // 文件中的偏移量相对其自身存储位置。先验证整数范围，随后才解引用。
  template <class T>
  bool Contains(const OffsetPtr<T>& ptr, size_t count = 1) const;

  template <class T, class U>
  const Array<T>* CheckedArray(const OffsetPtr<U>& ptr) const;

  bool ContainsString(const String& str) const;
  static double ReadFormat(const char* format, size_t size, const char* prefix);

 public:
  // noncpyable
  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;

  bool Exists() const;
  bool IsOpen() const;
  void Close();
  bool Remove();

  template <class T>
  T* Find(size_t offset);

  const path& file_path() const { return file_path_; }
  size_t file_size() const { return size_; }

 private:
  path file_path_;
  size_t size_ = 0;
  the<MappedFileImpl> file_;
};

// member function definitions

#define RIME_ALIGNED(size, T) ((size + alignof(T) - 1) & ~(alignof(T) - 1))

template <class T>
T* MappedFile::Allocate(size_t count) {
  if (count > (std::numeric_limits<size_t>::max)() / sizeof(T))
    return nullptr;
  return reinterpret_cast<T*>(
      AllocateAlignedBytes(sizeof(T) * count, alignof(T)));
}

inline char* MappedFile::AllocateAlignedBytes(size_t num_bytes,
                                              size_t alignment) {
  if (!IsOpen() || alignment == 0 || (alignment & (alignment - 1)) != 0)
    return nullptr;

  const size_t prev_size = size_;
  const size_t offset = (prev_size + alignment - 1) & ~(alignment - 1);
  if (offset < prev_size ||
      num_bytes > (std::numeric_limits<size_t>::max)() - offset)
    return nullptr;
  const size_t new_size = offset + num_bytes;
  if (new_size > capacity()) {
    // not enough space; grow the file
    const size_t new_capacity = (std::max)(new_size, capacity() * 2);
    if (!Resize(new_capacity) || !OpenReadWrite())
      return nullptr;
  }
  char* base = address();
  if (new_size > prev_size) {
    // zero-fill padding and allocated bytes
    std::memset(base + prev_size, 0, new_size - prev_size);
  }
  size_ = new_size;
  return base + offset;
}

template <class T>
T* MappedFile::Find(size_t offset) {
  if (!IsOpen() || offset > size_ || sizeof(T) > size_ - offset ||
      offset % alignof(T))
    return nullptr;
  return reinterpret_cast<T*>(address() + offset);
}

template <class T>
bool MappedFile::Contains(const OffsetPtr<T>& ptr, size_t count) const {
  if (!IsOpen() || !ptr)
    return false;
  const int64_t location = reinterpret_cast<const char*>(&ptr) - address();
  const int64_t offset = location + ptr.offset_;
  return offset >= 0 && static_cast<uint64_t>(offset) <= size_ &&
         offset % alignof(T) == 0 && count <= (size_ - offset) / sizeof(T);
}

template <class T, class U>
const Array<T>* MappedFile::CheckedArray(const OffsetPtr<U>& ptr) const {
  if (!Contains(ptr))
    return nullptr;
  const auto* array = reinterpret_cast<const Array<T>*>(ptr.get());
  const auto offset = reinterpret_cast<const char*>(array) - address();
  const auto available = size_ - offset;
  if (offset % alignof(Array<T>) || available < offsetof(Array<T>, at) ||
      array->size > (available - offsetof(Array<T>, at)) / sizeof(T))
    return nullptr;
  return array;
}

template <class T>
Array<T>* MappedFile::CreateArray(size_t array_size) {
  const auto header_size = offsetof(Array<T>, at);
  if (array_size > (std::numeric_limits<uint32_t>::max)() ||
      array_size >
          ((std::numeric_limits<size_t>::max)() - header_size) / sizeof(T))
    return nullptr;
  const size_t num_bytes = header_size + sizeof(T) * array_size;
  Array<T>* ret = reinterpret_cast<Array<T>*>(
      AllocateAlignedBytes(num_bytes, alignof(Array<T>)));
  if (!ret)
    return nullptr;
  ret->size = array_size;
  return ret;
}

// 版本目录不同的同名映射不能复用。池中只保留弱引用，在创建新映射时回收旧键。
template <class T>
an<T> GetMappedFile(const path& file_path, map<string, weak<T>>& pool) {
  auto key = file_path.to_utf8_string();
  auto found = pool.find(key);
  if (found != pool.end())
    if (auto existing = found->second.lock())
      return existing;
  for (auto it = pool.begin(); it != pool.end();) {
    if (it->second.expired())
      it = pool.erase(it);
    else
      ++it;
  }
  auto file = New<T>(file_path);
  pool.emplace(std::move(key), file);
  return file;
}

}  // namespace rime

#endif  // RIME_MAPPED_FILE_H_
