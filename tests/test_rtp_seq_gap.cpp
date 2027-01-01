/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// rtp解码器在序号不连续后恢复输出的回归用例
// 覆盖: 丢包或重新推流后，应丢弃画面直到下一个关键帧；关键帧只有一个包，且就是缺口后的第一个包时，也应从它开始恢复，否则会再丢失整个gop。
// Regression test for the rtp decoders after a gap of the sequence numbers: after packets are lost or the stream is pushed again, the pictures should be
// dropped until the next key frame. It should also recover from a key frame of only one packet which is the first packet after the gap, otherwise its
// whole gop is lost as well.

#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "Extension/CommonRtp.h"
#include "Rtsp/RtpCodec.h"
#include "ext-codec/H264Rtp.h"
#include "ext-codec/H265Rtp.h"
#include "ext-codec/MP2VRtp.h"
#include "ext-codec/VP8Rtp.h"
#include "ext-codec/VP9Rtp.h"

using namespace std;
using namespace mediakit;

namespace {

// 一个画面，或只有参数集
// A picture, or only parameter sets
struct Picture {
    vector<string> frames; // 解码器应输出的帧  The frames that the decoder should output
    vector<string> packets; // rtp负载  The payloads of the rtp packets
};

// 根据类型生成画面，data每次都不同。类型如下，大写为关键帧:
// Make a picture of this type, the data is different each time. The types are as below, and the uppercase ones are key frames:
// K/p: 一个包  One packet
// M/m: 三个包  Three packets
// S: 两个slice，每个一个包  Two slices, one packet for each
// A: 一个聚合包，包含参数集与关键帧  An aggregation packet with the parameter sets and a key frame
// c: 只有参数集，一个包  Only a parameter set, one packet
using MakePicture = function<Picture(char type, const string &data)>;

struct Result {
    string pictures; // 每个画面一个字符，未输出的为'.'  One character for each picture, '.' if it is not output
    vector<bool> gop; // 该画面有没有被当做gop的开始  Whether this picture is regarded as the start of a gop
};

void check(bool ok, const string &err) {
    if (!ok) {
        throw runtime_error(err);
    }
}

// 输入画面，每个字符为一个画面的类型。前面有'-'时丢失整个画面，有'<'、'|'、'>'时分别丢失第一个、第二个、最后一个包，有'~'时该画面没有mark。
// 除了上面的类型，'e'为一个没有负载的包，'N'与'M'相同，但第二个包之后插入一个没有负载的包。
// Input the pictures, each character is the type of a picture. The whole picture is lost if it is after '-', and the first, the second or the last packet
// is lost if it is after '<', '|' or '>'. It has no mark if it is after '~'.
// Besides the types above, 'e' is one packet without payload, and 'N' is the same as 'M' with a packet without payload inserted after the second one.
template <typename Decoder>
Result decode(const MakePicture &make, const string &types, bool use_mark = true, int first_seq = 100) {
    Result ret;
    map<string, size_t> frames;
    vector<size_t> remain;
    size_t last = 0;
    Decoder decoder;
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        auto it = frames.find(string(frame->data(), frame->size()));
        check(it != frames.end(), "an incomplete frame is output for " + types);
        check(it->second >= last, "the order of the frames is wrong for " + types);
        last = it->second;
        --remain[last];
        frames.erase(it);
        return true;
    });

    RtpInfo info(0x12345678, 1400, 90000, 96, 0, 0);
    while (first_seq--) {
        info.makeRtp(TrackVideo, "", 1, false, 0);
    }
    char lost = 0;
    bool no_mark = false;
    string received;
    for (auto type : types) {
        if (type == '-' || type == '<' || type == '|' || type == '>') {
            lost = type;
            continue;
        }
        if (type == '~') {
            no_mark = true;
            continue;
        }
        auto index = received.size();
        Picture picture { {}, { "" } };
        if (type != 'e') {
            picture = make(type == 'N' ? 'M' : type, string(1, char(0x40 + index)) + string(20, '\x5A'));
        }
        if (type == 'N') {
            picture.packets.insert(picture.packets.begin() + 2, "");
        }
        for (auto &frame : picture.frames) {
            frames.emplace(frame, index);
        }
        received.push_back(type);
        remain.emplace_back(picture.frames.size());
        ret.gop.push_back(false);
        for (size_t i = 0; i < picture.packets.size(); ++i) {
            auto end = i + 1 == picture.packets.size();
            auto &payload = picture.packets[i];
            auto rtp = info.makeRtp(TrackVideo, payload.data(), payload.size(), end && use_mark && !no_mark, index * 40);
            if (lost == '-' || (lost == '<' && i == 0) || (lost == '|' && i == 1) || (lost == '>' && end)) {
                continue;
            }
            if (decoder.inputRtp(rtp, false)) {
                ret.gop.back() = true;
            }
        }
        lost = 0;
        no_mark = false;
    }
    for (size_t i = 0; i < remain.size(); ++i) {
        ret.pictures.push_back(remain[i] ? '.' : received[i]);
    }
    return ret;
}

template <typename Decoder>
void expect(const string &name, const MakePicture &make, const string &types, const string &expected, bool use_mark = true, int first_seq = 100) {
    auto pictures = decode<Decoder>(make, types, use_mark, first_seq).pictures;
    check(pictures == expected, name + " input " + types + ", expected " + expected + ", but got " + pictures);
}

// 把帧数据分为三个包
// Split the data of a frame into three packets
vector<string> split(const string &data, const string &first, const string &middle, const string &last) {
    return { first + data.substr(0, 10), middle + data.substr(10, 5), last + data.substr(15) };
}

Picture makeH264(char type, const string &data) {
    const string start("\x00\x00\x00\x01", 4);
    const string sps = "\x67" + data, pps = "\x68" + data, key = "\x65\x88" + data, slice = "\x41\x9A" + data;
    // 第二个slice的first_mb_in_slice不为0
    // The first_mb_in_slice of the second slice is not 0
    const string second = "\x65\x48" + data;
    auto size = [](const string &nalu) { return string(1, '\0') + char(nalu.size()); };
    switch (type) {
        case 'K': return { { start + key }, { key } };
        case 'p': return { { start + slice }, { slice } };
        case 'M': return { { start + key }, split(key.substr(1), "\x7C\x85", "\x7C\x05", "\x7C\x45") };
        case 'm': return { { start + slice }, split(slice.substr(1), "\x5C\x81", "\x5C\x01", "\x5C\x41") };
        case 'S': return { { start + key, start + second }, { key, second } };
        case 'A': return { { start + sps, start + pps, start + key }, { "\x78" + size(sps) + sps + size(pps) + pps + size(key) + key } };
        default: return { { start + sps }, { sps } };
    }
}

Picture makeH265(char type, const string &data) {
    const string start("\x00\x00\x00\x01", 4);
    const string sps = "\x42\x01" + data, pps = "\x44\x01" + data, key = "\x26\x01\xAF" + data, slice = "\x02\x01\xD0" + data;
    // 第二个slice的first_slice_segment_in_pic_flag为0
    // The first_slice_segment_in_pic_flag of the second slice is 0
    const string second = "\x26\x01\x2F" + data;
    auto size = [](const string &nalu) { return string(1, '\0') + char(nalu.size()); };
    switch (type) {
        case 'K': return { { start + key }, { key } };
        case 'p': return { { start + slice }, { slice } };
        case 'M': return { { start + key }, split(key.substr(2), "\x62\x01\x93", "\x62\x01\x13", "\x62\x01\x53") };
        case 'm': return { { start + slice }, split(slice.substr(2), "\x62\x01\x81", "\x62\x01\x01", "\x62\x01\x41") };
        case 'S': return { { start + key, start + second }, { key, second } };
        case 'A': return { { start + sps, start + pps, start + key }, { "\x60\x01" + size(sps) + sps + size(pps) + pps + size(key) + key } };
        default: return { { start + sps }, { sps } };
    }
}

Picture makeVP8(char type, const string &data) {
    auto frame = (type == 'K' || type == 'M' ? string("\x00\x00\x00\x9D\x01\x2A", 6) : string("\x01\x00\x00", 3)) + data;
    if (type == 'K' || type == 'p') {
        return { { frame }, { "\x10" + frame } };
    }
    return { { frame }, split(frame, "\x10", string(1, '\0'), string(1, '\0')) };
}

Picture makeVP9(char type, const string &data) {
    auto key = type == 'K' || type == 'M';
    auto frame = (key ? "\x80\x49\x83\x42" : "\x84\x01\x02\x03") + data;
    // 负载描述中，P为帧间预测，B为开始，E为结束
    // In the payload descriptor, P is inter-picture prediction, B is the beginning and E is the end
    auto header = [key](int flags) { return string(1, char(flags | (key ? 0 : 0x40))); };
    if (type == 'K' || type == 'p') {
        return { { frame }, { header(0x0C) + frame } };
    }
    return { { frame }, split(frame, header(0x08), header(0x00), header(0x04)) };
}

Picture makeMP2V(char type, const string &data) {
    auto key = type != 'p' && type != 'm';
    auto frame = string("\x00\x00\x01\x00\x00", 5) + char(key ? 0x08 : 0x10) + data;
    if (type == 'S') {
        // 前两个包是序列头，第三个包才是图像头
        // The first two packets are the sequence header, and the picture header is in the third one
        frame = string("\x00\x00\x01\xB3", 4) + string(11, '\x5A') + frame;
    }
    auto header = string(2, '\0') + char(key ? 1 : 2) + string(1, '\0');
    if (type == 'K' || type == 'p') {
        return { { frame }, { header + frame } };
    }
    return { { frame }, split(frame, header, header, header) };
}

struct CommonDecoder : public CommonRtpDecoder {
    CommonDecoder() : CommonRtpDecoder(CodecOpus) {}
};

Picture makeCommon(char type, const string &data) {
    if (type == 'p') {
        return { { data }, { data } };
    }
    return { { data }, split(data, "", "", "") };
}

template <typename Decoder>
void testCodec(const string &name, const MakePicture &make) {
    // 没有丢包，包括序号回绕时
    // No packet is lost, also if the sequence number wraps around
    expect<Decoder>(name, make, "KppmpMmpKmp", "KppmpMmpKmp");
    expect<Decoder>(name, make, "KppmpMmpKmp", "KppmpMmpKmp", true, 65530);

    // 缺口后的第一个包就是整个关键帧
    // The first packet after the gap is a whole key frame
    expect<Decoder>(name, make, "Kp-pKpmp", "Kp.Kpmp");
    expect<Decoder>(name, make, "Mm-m-pKmpp", "Mm..Kmpp");
    auto gop = decode<Decoder>(make, "Kp-pKp").gop;
    check(gop[3] && !gop[1] && !gop[4], name + " does not return the start of the gop correctly after a gap");

    // 关键帧有多个包
    // The key frame has several packets
    expect<Decoder>(name, make, "Kp-pMpmp", "Kp.Mpmp");
    expect<Decoder>(name, make, "Kp<Mpp", "Kp...");

    // 缺口后不是关键帧，参考的画面可能已经丢失，下一个关键帧之前都不能输出
    // It is not a key frame after the gap. The pictures that it refers to may be lost, so nothing can be output until the next key frame
    expect<Decoder>(name, make, "Kp-ppmKp", "Kp...Kp");
    expect<Decoder>(name, make, "Kp-pmpMp", "Kp...Mp");
    expect<Decoder>(name, make, "Kp<mpKp", "Kp..Kp");

    // 画面不完整
    // The picture is incomplete
    expect<Decoder>(name, make, "Kp|mpKp", "Kp..Kp");
    expect<Decoder>(name, make, "Kp|MpKp", "Kp..Kp");
    expect<Decoder>(name, make, "Kp>mKmpm", "Kp.Kmpm");
    expect<Decoder>(name, make, "Kp>MpmKp", "Kp...Kp");

    // 缺口后的第一个包没有负载
    // The first packet after the gap has no payload
    expect<Decoder>(name, make, "Kp-pepKp", "Kp.e.Kp");
    expect<Decoder>(name, make, "Kp>meKmpm", "Kp.eKmpm");
    expect<Decoder>(name, make, "Kp>MepKp", "Kp.e.Kp");

    // 正在丢弃画面时又有缺口
    // There is another gap while the pictures are being dropped
    expect<Decoder>(name, make, "Kp-pp-pKpmp", "Kp...Kpmp");

    // 缺口跨过序号回绕: 65533为第一个包，丢失的包为65535
    // The sequence number wraps around in the gap: 65533 is the first packet and 65535 is lost
    expect<Decoder>(name, make, "Kp-p-pKpp", "Kp..Kpp", true, 65533);

    // 缺口前最后一个包的序号为0
    // The sequence number of the last packet before the gap is 0
    expect<Decoder>(name, make, "Kp-ppKp", "Kp..Kp", true, 65535);
    expect<Decoder>(name, make, "K|MpKp", "K..Kp", true, 65535);
}

template <typename Decoder>
void testH26x(const string &name, const MakePicture &make) {
    // 尚未收完的FU后有缺口，不能影响之后的FU
    // There is a gap after an unfinished FU, it must not affect the following FU
    expect<Decoder>(name, make, "Kp-p>mKmpm", "Kp..Kmpm");
    expect<Decoder>(name, make, "K>mKmpm", "K.Kmpm", true, 65534);

    // 缺口在FU中间，且之后的第一个包没有负载
    // The gap is in the middle of a FU and the first packet after it has no payload
    expect<Decoder>(name, make, "KpNpKp", "KpNpKp");
    expect<Decoder>(name, make, "Kp|NpKp", "Kp..Kp");

    // 参数集、聚合包和多个slice
    // Parameter sets, aggregation packets and several slices
    expect<Decoder>(name, make, "cKp-pcKpp", "cKp.cKpp");
    expect<Decoder>(name, make, "cKp-pcMpp", "cKp.cMpp");
    expect<Decoder>(name, make, "cKp-pcpKp", "cKp.c.Kp");
    expect<Decoder>(name, make, "Ap-pApmp", "Ap.Apmp");
    expect<Decoder>(name, make, "Sp-pSpmp", "Sp.Spmp");
    expect<Decoder>(name, make, "Sp<SpKp", "Sp..Kp");
    expect<Decoder>(name, make, "Sp>SpKp", "Sp..Kp");
}

} // namespace

int main() {
    try {
        testCodec<H264RtpDecoder>("H264", makeH264);
        testCodec<H265RtpDecoder>("H265", makeH265);
        testCodec<VP8RtpDecoder>("VP8", makeVP8);
        testCodec<VP9RtpDecoder>("VP9", makeVP9);
        testCodec<MP2VRtpDecoder>("MP2V", makeMP2V);
        testH26x<H264RtpDecoder>("H264", makeH264);
        testH26x<H265RtpDecoder>("H265", makeH265);

        // 第一个包之前没有缺口；mp2v则总是等待第一个关键帧
        // There is no gap before the first packet, but mp2v always waits for the first key frame
        expect<H264RtpDecoder>("H264", makeH264, "ppKp", "ppKp");
        expect<H265RtpDecoder>("H265", makeH265, "ppKp", "ppKp");
        expect<VP8RtpDecoder>("VP8", makeVP8, "ppKp", "ppKp");
        expect<VP9RtpDecoder>("VP9", makeVP9, "ppKp", "ppKp");

        // 没有mark时，下一帧的第一个包才会触发输出上一帧。缺口在上一帧之后，所以仍要输出它，但它不能结束丢帧，之后的帧仍不完整。最后一帧尚未输出
        // Without the mark, a frame is only output when the first packet of the next one arrives. It is before the gap, so it is still output, but it must
        // not end the dropping, because the frame after it is incomplete. The last one is not output yet
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "Kpp<mpKpp", "Kpp..Kp.", false);
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "KpM<mpKpp", "KpM..Kp.", false);
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "KpM-pKpp", "KpM.Kp.", false);
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "KpNpKpp", "KpNpKp.", false);
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "Kp|NpKpp", "Kp..Kp.", false);

        // 只有部分帧有mark时，根据缺口之前的上一帧判断尚未输出的帧是否完整
        // If only some frames have the mark, the frame before the last one decides whether the last one, which is not output yet, is complete
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "Kp~p~p-pKp", "Kppp.Kp");
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "K~p~pp>mKp", "Kppp.Kp");
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "Kp|NpKp", "Kp..Kp");

        // 丢弃一帧后，它的剩余分片即使包含图像头，也不能当做新的帧
        // After a frame is dropped, its remaining packets must not be regarded as a new frame, even if they contain the picture header
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "KpSpKp", "KpSpKp");
        expect<MP2VRtpDecoder>("MP2V", makeMP2V, "Kp|SpKp", "Kp..Kp");

        // 通用解码器在时间戳变化时输出上一帧，最后一帧尚未输出。丢失的包在一帧中间时应丢弃该帧，包括序号为0的包之后的
        // The common decoder outputs a frame when the timestamp changes, so the last one is not output yet. A frame should be dropped if packets in the
        // middle of it are lost, also directly after the packet with the sequence number 0
        expect<CommonDecoder>("common", makeCommon, "pmmpp", "pmmp.");
        expect<CommonDecoder>("common", makeCommon, "p|mmpp", "p.mp.");
        expect<CommonDecoder>("common", makeCommon, "p|mmpp", "p.mp.", true, 65535);
        expect<CommonDecoder>("common", makeCommon, "|mmpp", ".mp.", true, 0);
        // 没有负载的包不算丢包，但也不能掩盖它之前的丢包
        // A packet without payload is not a loss, but it must not hide the loss before it either
        expect<CommonDecoder>("common", makeCommon, "eNNpp", "eNNp.");
        expect<CommonDecoder>("common", makeCommon, "p|Npp", "p.p.");
    } catch (const std::exception &ex) {
        cerr << "test_rtp_seq_gap failed: " << ex.what() << endl;
        return 1;
    }
    cout << "test_rtp_seq_gap passed" << endl;
    return 0;
}
