//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_CONFIG_SOURCE_H_
#define RIME_CONFIG_SOURCE_H_

#include <rime/common.h>
#include <rime_api.h>

namespace rime {

// 缺失返回 "missing"，读取失败返回空串，成功返回十进制 CRC-32。
RIME_DLL string ConfigSourceChecksum(const path& file_path);

// 同步已写入的文件或目录。平台不支持目录同步时保留原子替换语义。
RIME_DLL bool SyncLivePath(const path& file, bool directory = false);

}  // namespace rime

#endif  // RIME_CONFIG_SOURCE_H_
