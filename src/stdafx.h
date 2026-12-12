#pragma once

#ifdef _WIN32

#include <helpers/foobar2000+atl.h>

#include <string>
#include <vector>

#else

// macOS: no ATL/WTL, only the plain SDK. The SDK root and SDK root/foobar2000 are on the include path
// (see CMakeLists.txt).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <foobar2000/SDK/foobar2000.h>
#include <foobar2000/helpers/helpers.h>

#endif
