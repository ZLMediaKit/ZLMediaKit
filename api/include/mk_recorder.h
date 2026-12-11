/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MK_RECORDER_API_H_
#define MK_RECORDER_API_H_

#include "mk_common.h"
#include "mk_util.h"

#ifdef __cplusplus
extern "C" {
#endif

// /////////////////////////////////////////flv录制/////////////////////////////////////////////  [AUTO-TRANSLATED:a084663f]
// /////////////////////////////////////////flv录制/////////////////////////////////////////////

typedef struct mk_flv_recorder_t *mk_flv_recorder;

/**
 * 创建flv录制器
 * @return
 * Create flv recorder
 * @return
 
 * [AUTO-TRANSLATED:7582cde1]
 */
API_EXPORT mk_flv_recorder API_CALL mk_flv_recorder_create();

/**
 * 释放flv录制器
 * @param ctx
 * Release flv recorder
 * @param ctx
 
 * [AUTO-TRANSLATED:c33c76bb]
 */
API_EXPORT void API_CALL mk_flv_recorder_release(mk_flv_recorder ctx);

/**
 * 开始录制flv
 * @param ctx flv录制器
 * @param vhost 虚拟主机
 * @param app 绑定的RtmpMediaSource的 app名
 * @param stream 绑定的RtmpMediaSource的 stream名
 * @param file_path 文件存放地址
 * @return 0:开始超过，-1:失败,打开文件失败或该RtmpMediaSource不存在
 * Start recording flv
 * @param ctx flv recorder
 * @param vhost virtual host
 * @param app app name of the bound RtmpMediaSource
 * @param stream stream name of the bound RtmpMediaSource
 * @param file_path file storage address
 * @return 0: start exceeds, -1: failure, file opening fails or the RtmpMediaSource does not exist
 
 * [AUTO-TRANSLATED:194cf3de]
 */
API_EXPORT int API_CALL mk_flv_recorder_start(mk_flv_recorder ctx, const char *vhost, const char *app, const char *stream, const char *file_path);

// /////////////////////////////////////////hls/mp4录制/////////////////////////////////////////////  [AUTO-TRANSLATED:99c61c68]
// /////////////////////////////////////////hls/mp4录制/////////////////////////////////////////////

/**
 * 获取录制状态
 * @param type 0:hls,1:MP4
 * @param vhost 虚拟主机
 * @param app 应用名
 * @param stream 流id
 * @return 录制状态,0:未录制, 1:正在录制
 * Get recording status
 * @param type 0: hls, 1: MP4
 * @param vhost virtual host
 * @param app application name
 * @param stream stream id
 * @return recording status, 0: not recording, 1: recording
 
 * [AUTO-TRANSLATED:0b1d374a]
 */
API_EXPORT int API_CALL mk_recorder_is_recording(int type, const char *vhost, const char *app, const char *stream);

/**
 * 开始录制
 * @param type 0:hls-ts,1:MP4,2:hls-fmp4,3:http-fmp4,4:http-ts
 * @param vhost 虚拟主机
 * @param app 应用名
 * @param stream 流id
 * @param customized_path 录像文件保存自定义目录，默认为空或null则自动生成
 * @param max_second mp4录制最大切片时间，单位秒，置0则采用配置文件配置
 * @return 1代表成功，0代表失败
 * Start recording
 * @param type 0: hls-ts, 1: MP4, 2: hls-fmp4, 3: http-fmp4, 4: http-ts
 * @param vhost virtual host
 * @param app application name
 * @param stream stream id
 * @param customized_path custom directory for saving recording files, defaults to empty or null, automatically generated
 * @param max_second maximum slice time for mp4 recording, in seconds, set to 0 to use the configuration file configuration
 * @return 1 represents success, 0 represents failure
 
 * [AUTO-TRANSLATED:0a1c8c3e]
 */
API_EXPORT int API_CALL mk_recorder_start(int type, const char *vhost, const char *app, const char *stream, const char *customized_path, size_t max_second);

/**
 * 停止录制
 * @param type 0:hls-ts,1:MP4,2:hls-fmp4,3:http-fmp4,4:http-ts
 * @param vhost 虚拟主机
 * @param app 应用名
 * @param stream 流id
 * @return 1:成功，0：失败
 * Stop recording
 * @param type 0: hls-ts, 1: MP4, 2: hls-fmp4, 3: http-fmp4, 4: http-ts
 * @param vhost virtual host
 * @param app application name
 * @param stream stream id
 * @return 1: success, 0: failure
 
 
 * [AUTO-TRANSLATED:df1638e7]
 */
API_EXPORT int API_CALL mk_recorder_stop(int type, const char *vhost, const char *app, const char *stream);



// 事件录像启动结果回调
// Event recording start result callback
typedef void(API_CALL *on_mk_recorder_start_task_result)(void *user_data, const char *path, const char *err);

/**
 * 开始事件视频录制
 * @param vhost 虚拟主机
 * @param app 应用名
 * @param stream 流id
 * @param path 录像文件保存相对路径，包括名称
 * @param back_ms 回溯录制时长
 * @param forward_ms 后续录制时长
 * @return 1:任务已提交，0:提交失败（找不到流或入队失败）
 * @note 该接口只表示任务是否提交成功，不等待录制启动完成；真实结果请使用 mk_recorder_start_task2
 *
 * Start event video recording
 * @param vhost Virtual host
 * @param app Application name
 * @param stream Stream id
 * @param path Relative path to save the recording file, including the name
 * @param back_ms Backtracking recording duration
 * @param forward_ms Forward recording duration
 * @return 1: task submitted, 0: submission failed (stream not found or enqueue failed)
 * @note This API only indicates whether the task was submitted; it does not wait for the recording to start.
 *       Use mk_recorder_start_task2 to get the actual result.
 * */
API_EXPORT int API_CALL mk_recorder_start_task(const char *vhost, const char *app, const char *stream, const char *path, uint32_t back_ms, uint32_t forward_ms);

/**
 * 开始事件视频录制（带结果回调）
 * @param vhost 虚拟主机
 * @param app 应用名
 * @param stream 流id
 * @param path 录像文件保存相对路径，包括名称
 * @param back_ms 回溯录制时长
 * @param forward_ms 后续录制时长
 * @param cb 启动结果回调；成功时 path 为实际录像路径，失败时 err 非空
 * @param user_data 回调用户数据
 * @param user_data_free 用户数据释放回调，可为空
 * @return 1:任务已提交，0:提交失败（返回 0 时不会触发回调）
 * @note 无论返回 0 还是 1，接口都会接管 user_data；返回 0 时会在返回前调用 user_data_free
 * @note user_data_free 可能在调用线程或 owner poller 线程执行
 * @note 回调参数 path/err 只在回调期间有效，如需保存请自行复制
 * @note 回调在 owner poller 线程执行，请勿在回调中做长时间阻塞操作
 *
 * Start event video recording with a result callback
 * @param cb Result callback; on success path is the actual recording path, otherwise err is non-empty
 * @param user_data User data passed to the callback
 * @param user_data_free Optional user data release callback
 * @return 1: task submitted, 0: submission failed (no callback is invoked when 0 is returned)
 * @note The API takes ownership of user_data in both cases; user_data_free is invoked before returning 0.
 * @note user_data_free may run in the calling thread or in the owner poller thread.
 * @note The path/err arguments are only valid during the callback; copy them if you need to keep them.
 * @note The callback runs in the owner poller thread; do not block in the callback.
 * */
API_EXPORT int API_CALL mk_recorder_start_task2(const char *vhost, const char *app, const char *stream, const char *path,
                                                uint32_t back_ms, uint32_t forward_ms,
                                                on_mk_recorder_start_task_result cb, void *user_data,
                                                on_user_data_free user_data_free);


/**
 * 加载mp4列表
 * @param vhost 虚拟主机
 * @param app app
 * @param stream 流id
 * @param file_path 文件路径
 * @param file_repeat 循环解复用
 * @param ini 配置
 */
API_EXPORT void API_CALL mk_load_mp4_file(const char *vhost, const char *app, const char *stream, const char *file_path, int file_repeat);
API_EXPORT void API_CALL mk_load_mp4_file2(const char *vhost, const char *app, const char *stream, const char *file_path, int file_repeat, mk_ini ini);

#ifdef __cplusplus
}
#endif

#endif /* MK_RECORDER_API_H_ */
