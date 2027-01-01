# 查找 libsrtp2，可通过 SRTP_PREFIX 指定安装前缀
# Find libsrtp2, SRTP_PREFIX can be set to its installation prefix
#
# 输出变量，前两个也可由用户直接指定
# Result variables, the first two can also be set by the user
#  SRTP_INCLUDE_DIRS
#  SRTP_LIBRARIES
#  SRTP_FOUND

find_path(SRTP_INCLUDE_DIRS
  NAMES srtp2/srtp.h
  HINTS ${SRTP_PREFIX}
  PATH_SUFFIXES include)

find_library(SRTP_LIBRARIES
  NAMES srtp2
  HINTS ${SRTP_PREFIX}
  PATH_SUFFIXES lib)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(SRTP DEFAULT_MSG SRTP_LIBRARIES SRTP_INCLUDE_DIRS)

mark_as_advanced(SRTP_INCLUDE_DIRS SRTP_LIBRARIES)
