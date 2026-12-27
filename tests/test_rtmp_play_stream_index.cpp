/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RTMP 播放回复的 stream id 回归用例
// 覆盖: 播放的流还未注册时，播放器紧接着play发送SetBufferLength(stream id为0)，流注册后的回复仍应使用play所在的stream id。
// Regression test for the stream id of the RTMP play response: the player sends SetBufferLength (stream id 0) right after play while
// the stream is not registered yet, the response after the registration should still use the stream id of play.

#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Network/TcpClient.h"
#include "Network/TcpServer.h"
#include "Rtmp/RtmpSession.h"
#include "Rtmp/amf.h"
#include "Thread/semaphore.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

static constexpr char kApp[] = "live";
static constexpr char kStream[] = "test";

class TestPlayer : public TcpClient, public RtmpProtocol {
public:
    using Ptr = std::shared_ptr<TestPlayer>;
    using TcpClient::TcpClient;

    // 收到onMetaData后触发，参数为play所在的stream id以及回复中不一致的个数
    // Triggered when onMetaData is received, the arguments are the stream id of play and the count of mismatched replies
    function<void(int stream_index, int mismatched)> on_result;

protected:
    void onConnect(const SockException &ex) override {
        if (ex) {
            return;
        }
        startClientSession([this]() {
            AMFValue obj(AMF_OBJECT);
            obj.set("app", kApp);
            obj.set("tcUrl", string("rtmp://127.0.0.1/") + kApp);
            sendInvoke("connect", obj);
        }, false);
    }

    void onRecv(const Buffer::Ptr &buf) override { onParseRtmp(buf->data(), buf->size()); }
    void onError(const SockException &) override {}
    void onSendRawData(Buffer::Ptr buffer) override { send(std::move(buffer)); }

    void onRtmpChunk(RtmpPacket::Ptr packet) override {
        if (packet->type_id != MSG_CMD && packet->type_id != MSG_DATA) {
            return;
        }
        AMFDecoder dec(packet->buffer, 0);
        auto type = dec.load<string>();
        if (type == "_result") {
            dec.load<AMFValue>();
            if (!_connected) {
                _connected = true;
                sendInvoke("createStream", AMFValue(AMF_NULL));
                return;
            }
            dec.load<AMFValue>();
            _play_index = dec.load<AMFValue>().as_integer();
            play();
        } else if (type == "onStatus" || type == "onMetaData") {
            _mismatched += (int)packet->stream_index != _play_index;
            if (type == "onMetaData") {
                on_result(_play_index, _mismatched);
            }
        }
    }

private:
    void play() {
        AMFEncoder enc;
        enc << "play" << ++_send_req_id << nullptr << string(kStream);
        _stream_index = _play_index;
        sendRequest(MSG_CMD, enc.data());
        // 用户控制消息的stream id固定为0
        // The stream id of user control messages is always 0
        _stream_index = 0;
        sendSetBufferLength(_play_index, 3000);
    }

private:
    bool _connected = false;
    int _play_index = 0;
    int _mismatched = 0;
};

void test() {
    auto poller = EventPollerPool::Instance().getPoller();
    auto server = std::make_shared<TcpServer>(poller);
    server->start<RtmpSession>(0, "127.0.0.1");

    // 播放器未找到流时再推流
    // Publish the stream after the player fails to find it
    int tag = 0;
    MultiMediaSourceMuxer::Ptr muxer;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastNotFoundStream, [&](BroadcastNotFoundStreamArgs) {
        poller->doDelayTask(100, [&]() {
            ProtocolOption option;
            option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
            muxer = std::make_shared<MultiMediaSourceMuxer>(MediaTuple { DEFAULT_VHOST, kApp, kStream, "" }, 0.0f, option);
            auto track = Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
            muxer->addTrack(track);
            muxer->addTrackCompleted();
            for (int i = 0; i < 10; ++i) {
                auto frame = Factory::getFrameFromBuffer(CodecG711A, std::make_shared<BufferString>(string(160, 'a')), i * 20, i * 20);
                frame->setIndex(track->getIndex());
                muxer->inputFrame(frame);
            }
            return 0;
        });
    });

    semaphore sem;
    atomic<int> index { -1 };
    atomic<int> mismatched { -1 };
    auto player = std::make_shared<TestPlayer>(poller);
    player->on_result = [&](int stream_index, int count) {
        index = stream_index;
        mismatched = count;
        sem.post();
    };
    poller->sync([&]() { player->startConnect("127.0.0.1", server->getPort()); });
    // 超时后同样结束等待
    // Also stop waiting when it times out
    auto timeout = poller->doDelayTask(10 * 1000, [&]() {
        sem.post();
        return 0;
    });
    sem.wait();
    timeout->cancel();
    NoticeCenter::Instance().delListener(&tag);
    poller->sync([&]() {
        player = nullptr;
        muxer = nullptr;
        server = nullptr;
    });

    if (index <= 0) {
        throw runtime_error("the player should receive the play response");
    }
    if (mismatched != 0) {
        throw runtime_error("the play response should use the stream id of play, mismatched: " + to_string(mismatched.load()));
    }
}

} // namespace

int main() {
    Logger::Instance().add(std::make_shared<ConsoleChannel>());
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    try {
        test();
        cout << "test_rtmp_play_stream_index passed" << endl;
        return 0;
    } catch (exception &ex) {
        cerr << "test_rtmp_play_stream_index failed: " << ex.what() << endl;
        return -1;
    }
}
