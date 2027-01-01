# MIT License
#
# Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.
#

aux_source_directory(. TEST_SRC_LIST)

find_package(PCAP QUIET)

# 门禁用例白名单：仅收录不依赖网络、命令行参数与外部文件，且执行完即以退出码
# 表明结果的测试程序。本目录其余程序多为服务型或压测工具(运行后不会自行退出)，
# 全量注册会使 ctest 永远挂起，故采用白名单而非自动收录。
# Gating test whitelist: only programs that need no network, no command-line arguments and no
# external files, and that finish on their own and report the outcome through the exit code.
# Most of the other programs here are long-running services or benchmarks that never exit by
# themselves, so registering everything would hang ctest; hence a whitelist rather than
# automatic discovery.
# 仅收录仓库中确实存在、且已实测可通过的用例。其余候选的现状：
#   test_vp9_rtp                        当前为失败状态，待单独修复后并入
#   test_rtcp_nack                      仅在启用 WebRTC 时构建，尚未验证
# Only cases that exist in the repository and are verified to pass are listed. The remaining
# candidates: test_vp9_rtp currently fails and will be added once fixed; test_rtcp_nack is built
# only with WebRTC enabled and is not verified yet.
set(GATING_TESTS
  test_api_secret
  test_av1_rtmp
  test_dts_generator
  test_find_async
  test_amf
  test_h26x_short_frame
  test_rtp_sei_dts
  test_hls_cookie_data
  test_hls_master_playlist
  test_mp4_open_missing_file
  test_mp4_record_split
  test_http_cookie_path_bounds
  test_http_string_body
  test_mp4_multi_audio_track
  test_media_source_tracks
  test_mp4_vod_path_limit
  test_muxer_duplicate_track
  test_rtcp_xr_bounds
  test_player_proxy_multi_track
  test_process_exit_code
  test_rtcp_sdes_bounds
  test_rtmp_audio_bounds
  test_rtp_encoder_safety
  test_rtmp_play_stream_index
  test_mp4_send_rtp_tail
  test_rtp_server_start_failure
  test_rtp_session_bounds
  test_rtp_reassembly_bounds
  test_mp4_vod_concurrent
  test_rtsp_play_track
  test_session_media_info
  test_rtp_server_c_api
  test_srt_caller_port
  test_srt_crypto_bounds
  test_srt_packet_bounds
  test_sortor
  test_sdp_parser
  test_stun_attribute_bounds
  test_ice_agent_response
  test_webrtc_regression
  test_webrtc_username_bounds)

foreach(TEST_SRC ${TEST_SRC_LIST})
  get_filename_component(TEST_EXE_NAME ${TEST_SRC} NAME_WE)

  if(NOT PCAP_FOUND)
    # message(WARNING "PCAP 未找到")
    if("${TEST_EXE_NAME}" MATCHES "test_rtp_pcap")
      continue()
    endif()
  endif()

  if(NOT TARGET mk_api)
    # C API 未开启时跳过调用 C API 的用例
    if("${TEST_EXE_NAME}" MATCHES "test_rtp_server_c_api")
      continue()
    endif()
  endif()

  if(NOT TARGET ZLMediaKit::WebRTC)
    # 暂时过滤掉依赖 WebRTC 的测试模块
    if("${TEST_EXE_NAME}" MATCHES "test_rtcp_nack|test_webrtc_regression|test_turn_allocation|test_stun_attribute_bounds|test_webrtc_username_bounds|test_ice_agent_response")
      continue()
    endif()
  endif()

  if(NOT TARGET ZLMediaKit::SRT)
    # SRT 未开启时跳过依赖 srt 头的用例
    if("${TEST_EXE_NAME}" MATCHES "test_srt_caller_port|test_srt_crypto_bounds|test_srt_packet_bounds")
      continue()
    endif()
  endif()

  if(WIN32)
    # 该用例依赖/bin/sh与信号
    # This test depends on /bin/sh and signals
    if("${TEST_EXE_NAME}" MATCHES "test_process_exit_code")
      continue()
    endif()
  endif()

  message(STATUS "add test: ${TEST_EXE_NAME}")
  add_executable(${TEST_EXE_NAME} ${TEST_SRC})
  target_compile_options(${TEST_EXE_NAME}
    PRIVATE ${COMPILE_OPTIONS_DEFAULT})

  target_compile_definitions(${TEST_EXE_NAME}
    PRIVATE ${MK_COMPILE_DEFINITIONS})

  if(USE_SOLUTION_FOLDERS)
    SET_PROPERTY(TARGET ${TEST_EXE_NAME} PROPERTY FOLDER "test")
  endif()

  if("${TEST_EXE_NAME}" MATCHES "test_rtp_server_c_api")
    target_link_libraries(${TEST_EXE_NAME} mk_api)
  elseif(CMAKE_SYSTEM_NAME MATCHES "Linux")

    target_link_libraries(${TEST_EXE_NAME} -Wl,--start-group ${MK_LINK_LIBRARIES} -Wl,--end-group)
  else()
    target_link_libraries(${TEST_EXE_NAME} ${MK_LINK_LIBRARIES})
  endif()

  if(${TEST_EXE_NAME} IN_LIST GATING_TESTS)
    add_test(NAME ${TEST_EXE_NAME} COMMAND ${TEST_EXE_NAME})
    # 单个用例正常在秒级内结束，超时即判失败，避免卡住整条流水线
    # A single case finishes within seconds; time out instead of stalling the pipeline
    set_tests_properties(${TEST_EXE_NAME} PROPERTIES TIMEOUT 120)
  endif()
endforeach()

if(TARGET test_process_exit_code)
  target_sources(test_process_exit_code PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../server/Process.cpp)
endif()

if(TARGET test_rtp_pcap)
  target_include_directories(test_rtp_pcap SYSTEM PRIVATE ${PCAP_INCLUDE_DIRS})
  target_link_libraries(test_rtp_pcap  ${PCAP_LIBRARIES})
endif()

if(TARGET test_find_async)
  target_sources(test_find_async PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../server/FFmpegSource.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../server/Process.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../server/System.cpp)
endif()
