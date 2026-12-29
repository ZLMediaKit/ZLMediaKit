# 查找 x264
# Find x264
#
# 输出变量，前两个也可由用户直接指定
# Result variables, the first two can also be set by the user
#  X264_INCLUDE_DIRS
#  X264_LIBRARIES
#  X264_FOUND

find_path(X264_INCLUDE_DIRS
  NAMES x264.h)

# MSVC 下静态库名为 libx264.lib，动态库的导入库名为 libx264.dll.lib
# With MSVC the static library is libx264.lib and the import library is libx264.dll.lib
find_library(X264_LIBRARIES
  NAMES x264 libx264 libx264.dll)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(X264 DEFAULT_MSG X264_LIBRARIES X264_INCLUDE_DIRS)

mark_as_advanced(X264_INCLUDE_DIRS X264_LIBRARIES)
