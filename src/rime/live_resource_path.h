//
// Copyright RIME Developers
// Distributed under the BSD License
//
#ifndef RIME_LIVE_RESOURCE_PATH_H_
#define RIME_LIVE_RESOURCE_PATH_H_

#include <rime/common.h>

namespace rime {

inline bool ValidLiveResourceName(const string& name) {
  if (name.empty() || name.front() == '.' || name.front() == '/' ||
      name.back() == '/' || name.find("/.") != string::npos ||
      name.find("//") != string::npos ||
      name.find_first_of(":\\") != string::npos ||
      name.find('\0') != string::npos || path(name).has_root_path())
    return false;
  return true;
}

inline bool IsLiveGeneration(const string& name) {
  if (name.size() != 36)
    return false;
  for (size_t i = 0; i < name.size(); ++i) {
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? name[i] != '-'
             : !((name[i] >= '0' && name[i] <= '9') ||
                 (name[i] >= 'a' && name[i] <= 'f')))
      return false;
  }
  return true;
}

}  // namespace rime

#endif  // RIME_LIVE_RESOURCE_PATH_H_
