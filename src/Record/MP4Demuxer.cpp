/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifdef ENABLE_MP4

#include <algorithm>
#include <cstdlib>
#include "MP4Demuxer.h"
#include "Util/File.h"
#include "Util/logger.h"
#include "Extension/Factory.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace std;
using namespace toolkit;

namespace mediakit {

MP4Demuxer::~MP4Demuxer() {
    closeMP4();
}

void MP4Demuxer::openMP4(const string &file) {
    closeMP4();

    if (File::is_dir(file)) {
        throw std::runtime_error(string("打开文件失败(目标为目录):") + file);
    }
    _mp4_file = std::make_shared<MP4FileDisk>();
    _mp4_file->openFile(file.data(), "rb");
    _mov_reader = _mp4_file->createReader();
    getAllTracks();
    _duration_ms = mov_reader_getduration(_mov_reader.get());
}

void MP4Demuxer::closeMP4() {
    _mov_reader.reset();
    _mp4_file.reset();
}

int MP4Demuxer::getAllTracks() {
    static mov_reader_trackinfo_t s_on_track = {
            [](void *param, uint32_t track, uint8_t object, int width, int height, const void *extra, size_t bytes) {
                //onvideo
                MP4Demuxer *thiz = (MP4Demuxer *)param;
                thiz->onVideoTrack(track,object,width,height,extra,bytes);
            },
            [](void *param, uint32_t track, uint8_t object, int channel_count, int bit_per_sample, int sample_rate, const void *extra, size_t bytes) {
                //onaudio
                MP4Demuxer *thiz = (MP4Demuxer *)param;
                thiz->onAudioTrack(track,object,channel_count,bit_per_sample,sample_rate,extra,bytes);
            },
            [](void *param, uint32_t track, uint8_t object, const void *extra, size_t bytes) {
                //onsubtitle, do nothing
            }
    };
    return mov_reader_getinfo(_mov_reader.get(),&s_on_track,this);
}

int MP4Demuxer::makeTrackIndex(TrackType type) const {
    // 不同mp4文件的track_id不会完全一致，因此以"同类型的第几个track"生成index，确保多文件时能互相对应且同类型的多个track不冲突
    // The track_id differs between mp4 files, so the index is made from the ordinal of the track within its type,
    // which matches the tracks of multiple files and keeps multiple tracks of the same type distinct
    int index = type;
    for (auto &pr : _tracks) {
        if (pr.second->getTrackType() == type) {
            index += TrackMax;
        }
    }
    return index;
}

void MP4Demuxer::onVideoTrack(uint32_t track, uint8_t object, int width, int height, const void *extra, size_t bytes) {
    auto video = Factory::getTrackByCodecId(getCodecByMovId(object));
    if (!video) {
        return;
    }
    video->setIndex(makeTrackIndex(TrackVideo));
    _tracks.emplace(track, video);
    if (extra && bytes) {
        video->setExtraData((uint8_t *)extra, bytes);
    }
}

void MP4Demuxer::onAudioTrack(uint32_t track, uint8_t object, int channel_count, int bit_per_sample, int sample_rate, const void *extra, size_t bytes) {
    auto audio = Factory::getTrackByCodecId(getCodecByMovId(object), sample_rate, channel_count, bit_per_sample / channel_count);
    if (!audio) {
        return;
    }
    audio->setIndex(makeTrackIndex(TrackAudio));
    _tracks.emplace(track, audio);
    if (extra && bytes) {
        audio->setExtraData((uint8_t *)extra, bytes);
    }
}

int64_t MP4Demuxer::seekTo(int64_t stamp_ms) {
    if(0 != mov_reader_seek(_mov_reader.get(),&stamp_ms)){
        return -1;
    }
    return stamp_ms;
}

struct Context {
    Context(MP4Demuxer *ptr) : thiz(ptr) {}
    MP4Demuxer *thiz;
    int flags = 0;
    int64_t pts = 0;
    int64_t dts = 0;
    uint32_t track_id = 0;
    BufferRaw::Ptr buffer;
};

Frame::Ptr MP4Demuxer::readFrame(bool &keyFrame, bool &eof) {
    keyFrame = false;
    eof = false;

    static mov_reader_onread2 mov_onalloc = [](void *param, uint32_t track_id, size_t bytes, int64_t pts, int64_t dts, int flags) -> void * {
        Context *ctx = (Context *) param;
        ctx->pts = pts;
        ctx->dts = dts;
        ctx->flags = flags;
        ctx->track_id = track_id;

        ctx->buffer = ctx->thiz->_buffer_pool.obtain2();
        ctx->buffer->setCapacity(bytes + 1);
        ctx->buffer->setSize(bytes);
        return ctx->buffer->data();
    };

    Context ctx(this);
    auto ret = mov_reader_read2(_mov_reader.get(), mov_onalloc, &ctx);
    switch (ret) {
        case 0 : {
            eof = true;
            return nullptr;
        }

        case 1 : {
            keyFrame = ctx.flags & MOV_AV_FLAG_KEYFREAME;
            return makeFrame(ctx.track_id, ctx.buffer, ctx.pts, ctx.dts);
        }

        default : {
            eof = true;
            WarnL << "读取mp4文件数据失败:" << ret;
            return nullptr;
        }
    }
}

Frame::Ptr MP4Demuxer::makeFrame(uint32_t track_id, Buffer::Ptr buf, int64_t pts, int64_t dts) {
    auto it = _tracks.find(track_id);
    if (it == _tracks.end()) {
        return nullptr;
    }
    Frame::Ptr ret;
    auto codec = it->second->getCodecId();
    switch (codec) {
        case CodecH264:
        case CodecH265: {
            auto bytes = buf->size();
            auto data = buf->data();
            size_t offset = 0;
            while (offset < bytes) {
                if (bytes - offset < 4) {
                    // 剩余数据不足一个 NAL 长度字段，拒绝畸形样本
                    return nullptr;
                }
                uint32_t frame_len;
                memcpy(&frame_len, data + offset, 4);
                frame_len = ntohl(frame_len);
                if (frame_len > bytes - offset - 4) {
                    // 使用减法校验，避免 frame_len + offset + 4 在 32 位上溢出
                    return nullptr;
                }
                memcpy(data + offset, "\x00\x00\x00\x01", 4);
                offset += (static_cast<size_t>(frame_len) + 4);
            }
            ret = Factory::getFrameFromBuffer(codec, std::move(buf), dts, pts);
            break;
        }

        default: {
            ret = Factory::getFrameFromBuffer(codec, std::move(buf), dts, pts);
            break;
        }
    }
    if (ret) {
        ret->setIndex(it->second->getIndex());
        it->second->inputFrame(ret);
    }
    return ret;
}

vector<Track::Ptr> MP4Demuxer::getTracks(bool ready) const {
    vector<Track::Ptr> ret;
    for (auto &pr : _tracks) {
        if (ready && !pr.second->ready()) {
            continue;
        }
        ret.push_back(pr.second);
    }
    return ret;
}

uint64_t MP4Demuxer::getDurationMS() const {
    return _duration_ms;
}

/////////////////////////////////////////////////////////////////////////////////

static string normalizePathSeparators(string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

static string ensureTrailingSlash(string path) {
    if (!path.empty() && path.back() != '/') {
        path.push_back('/');
    }
    return path;
}

#if defined(_WIN32)
static DWORD queryFinalPathByHandle(HANDLE handle, DWORD flags, string &out) {
    out.assign(MAX_PATH, '\0');
    DWORD written = GetFinalPathNameByHandleA(handle, &out[0], static_cast<DWORD>(out.size()), flags);
    if (written >= out.size()) {
        // 缓冲区不足时返回值包含末尾 '\0'，按需扩容后重取一次
        out.resize(static_cast<size_t>(written) + 1, '\0');
        written = GetFinalPathNameByHandleA(handle, &out[0], static_cast<DWORD>(out.size()), flags);
    }
    if (written == 0) {
        out.clear();
        return 0;
    }
    if (written >= out.size()) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        out.clear();
        return 0;
    }
    out.resize(written);
    return written;
}
#endif

// 解析已存在路径的规范绝对路径（展开符号链接与相对段），仅用于目录边界比对；不存在或失败返回空串
// Resolve the canonical path of an existing file or directory (expanding symlinks and relative segments)
// for containment checks; returns an empty string if the path does not exist or resolution fails.
static string canonicalizeExistingPath(const string &path) {
    if (path.empty() || path.find('\0') != string::npos) {
        return "";
    }
#if defined(_WIN32)
    HANDLE handle = CreateFileA(
        path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return "";
    }
    // 优先使用 FILE_NAME_NORMALIZED | VOLUME_NAME_NT（不依赖盘符，兼容无盘符 NTFS 挂载点与 SMB/UNC 共享）；
    // 在 SMB/UNC 上若祖先目录仅具遍历权限导致规范名查询返回拒绝访问，回退到 FILE_NAME_OPENED | VOLUME_NAME_NT
    // （句柄打开时已由内核解析重解析点/符号链接，仍保持目录边界约束）
    // Prefer FILE_NAME_NORMALIZED | VOLUME_NAME_NT (drive-letter-independent); fall back to
    // FILE_NAME_OPENED | VOLUME_NAME_NT when traverse-only SMB ancestors deny normalized queries.
    string resolved;
    DWORD written = queryFinalPathByHandle(handle, FILE_NAME_NORMALIZED | VOLUME_NAME_NT, resolved);
    if (written == 0) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED || err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED) {
            written = queryFinalPathByHandle(handle, FILE_NAME_OPENED | VOLUME_NAME_NT, resolved);
        }
    }
    CloseHandle(handle);
    if (written == 0) {
        return "";
    }
    resolved = normalizePathSeparators(std::move(resolved));
    for (auto &ch : resolved) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return resolved;
#else
    std::unique_ptr<char, decltype(&std::free)> resolved(realpath(path.c_str(), nullptr), &std::free);
    if (!resolved) {
        return "";
    }
    return string(resolved.get());
#endif
}

static bool isCanonicalPathWithinRoot(const string &canonical_target, const string &canonical_root_with_slash) {
    if (canonical_target.empty() || canonical_root_with_slash.empty()) {
        return false;
    }
    return start_with(canonical_target, canonical_root_with_slash) && canonical_target.size() > canonical_root_with_slash.size();
}

static void validateWithinRootDir(const string &path, const string &canonical_root_with_slash) {
    auto canonical = canonicalizeExistingPath(path);
    if (canonical.empty()) {
        throw std::runtime_error(string("打开文件失败:") + path);
    }
    if (!isCanonicalPathWithinRoot(canonical, canonical_root_with_slash)) {
        throw std::invalid_argument(string("mp4 path escapes root directory: ") + path);
    }
}

// 把文件路径限制在root_dir目录内（词法层，统一处理 '/' 与 '\' 分隔符，拒绝任何 '..' 段）
// Restrict a file path within root_dir at the lexical level (normalizing '/' and '\', rejecting any '..' segment)
static string limitToRootDir(const string &file, string root_dir) {
    if (file.find('\0') != string::npos) {
        throw std::invalid_argument("invalid mp4 path containing NUL");
    }
    root_dir = ensureTrailingSlash(normalizePathSeparators(std::move(root_dir)));
    string normalized = normalizePathSeparators(file);
    // 已经是root_dir内的完整路径时先去掉该前缀，其他路径一律视为相对root_dir的路径
    string relative = start_with(normalized, root_dir) ? normalized.substr(root_dir.size()) : normalized;
    for (const auto &seg : split(relative, "/")) {
        if (seg == "..") {
            throw std::invalid_argument(string("mp4 path escapes root directory: ") + file);
        }
    }
    return File::absolutePath(relative, root_dir);
}

void MultiMP4Demuxer::openMP4(const string &files_string, const string &root_dir) {
    string canonical_root;
    if (!root_dir.empty()) {
        canonical_root = canonicalizeExistingPath(root_dir);
        if (canonical_root.empty()) {
            throw std::runtime_error(string("打开文件失败:") + files_string);
        }
        canonical_root = ensureTrailingSlash(std::move(canonical_root));
    }

    std::vector<std::string> files;
    const string dir_candidate = root_dir.empty() ? files_string : limitToRootDir(files_string, root_dir);
    if (File::is_dir(dir_candidate)) {
        if (!canonical_root.empty()) {
            validateWithinRootDir(dir_candidate, canonical_root);
        }
        string escaped_path;
        File::scanDir(dir_candidate, [&](const string &path, bool is_dir) {
            if (!escaped_path.empty()) {
                return false;
            }
            if (!canonical_root.empty() && (is_dir || end_with(path, ".mp4"))) {
                auto canonical = canonicalizeExistingPath(path);
                if (!isCanonicalPathWithinRoot(canonical, canonical_root)) {
                    escaped_path = path;
                    return false;
                }
            }
            if (!is_dir && end_with(path, ".mp4")) {
                files.emplace_back(path);
            }
            return true;
        }, true);
        if (!escaped_path.empty()) {
            throw std::invalid_argument(string("mp4 path escapes root directory: ") + escaped_path);
        }
        std::sort(files.begin(), files.end());
    } else {
        files = split(files_string, ";");
        if (!root_dir.empty()) {
            // 拆分后才得到真正要打开的文件，所以必须在此处逐个限制目录并校验规范路径
            for (auto &file : files) {
                file = limitToRootDir(file, root_dir);
                validateWithinRootDir(file, canonical_root);
            }
        }
    }

    uint64_t duration_ms = 0;
    for (auto &file : files) {
        auto demuxer = std::make_shared<MP4Demuxer>();
        demuxer->openMP4(file);
        _demuxers.emplace(duration_ms, demuxer);
        duration_ms += demuxer->getDurationMS();
    }
    CHECK(!_demuxers.empty());
    _it = _demuxers.begin();
    for (auto &track : _it->second->getTracks(false)) {
        _tracks.emplace(track->getIndex(), track->clone());
    }
}

uint64_t MultiMP4Demuxer::getDurationMS() const {
    return _demuxers.empty() ? 0 : _demuxers.rbegin()->first + _demuxers.rbegin()->second->getDurationMS();
}

void MultiMP4Demuxer::closeMP4() {
    _demuxers.clear();
    _it = _demuxers.end();
    _tracks.clear();
}

int64_t MultiMP4Demuxer::seekTo(int64_t stamp_ms) {
    if (stamp_ms >= (int64_t)getDurationMS()) {
        return -1;
    }
    _it = std::prev(_demuxers.upper_bound(stamp_ms));
    return _it->first + _it->second->seekTo(stamp_ms - _it->first);
}

Frame::Ptr MultiMP4Demuxer::readFrame(bool &keyFrame, bool &eof) {
    if (_it == _demuxers.end()) {
        // 上次已经读到最后一个文件的结尾
        // The end of the last file was already reached
        keyFrame = false;
        eof = true;
        return nullptr;
    }
    for (;;) {
        auto ret = _it->second->readFrame(keyFrame, eof);
        if (ret) {
            auto ret2 = std::make_shared<FrameStamp>(ret);
            ret2->setStamp(_it->first + ret->dts(), _it->first + ret->pts());
            ret = std::move(ret2);
            auto it = _tracks.find(ret->getIndex());
            if (it != _tracks.end()) {
                it->second->inputFrame(ret);
            }
        }
        if (eof && _it != _demuxers.end()) {
            // 切换到下一个文件
            if (++_it == _demuxers.end()) {
                // 已经是最后一个文件了
                eof = true;
                return nullptr;
            }
            // 下一个文件从头开始播放
            _it->second->seekTo(0);
            continue;
        }
        return ret;
    }
}

std::vector<Track::Ptr> MultiMP4Demuxer::getTracks(bool trackReady) const {
    std::vector<Track::Ptr> ret;
    for (auto &pr : _tracks) {
        if (!trackReady || pr.second->ready()) {
            ret.emplace_back(pr.second);
        }
    }
    return ret;
}

}//namespace mediakit
#endif// ENABLE_MP4
