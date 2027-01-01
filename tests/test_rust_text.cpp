#ifdef ENABLE_RUST_PARSER

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include "Common/Parser.h"
#include "Common/strCoding.h"
#include "Http/HttpChunkedSplitter.h"
#include "Rtsp/Rtsp.h"
#include <zlm_ffi.h>
#ifdef ENABLE_WEBRTC
#include "../webrtc/Sdp.h"
#endif

using namespace mediakit;
using namespace std;

namespace {

void require(bool ok, const char *reason) {
    if (!ok) {
        throw runtime_error(reason);
    }
}

void testParser() {
    Parser parser;
    const string body("\0x\xff", 3);
    auto packet = "GET /live?a=1&a=2 HTTP/1.1\nX-Test :  x:y \t\r\nx-test: b\r\n\r\n" + body;
    parser.parse(packet.data(), packet.size());
    require(parser.method() == "GET" && parser.url() == "/live" && parser.protocol() == "HTTP/1.1", "request line");
    require(parser.getUrlArgs().count("a") == 2 && parser.params() == "a=1&a=2", "repeated query");
    require(parser.getHeader().count("X-TEST") == 2 && parser["x-test"] == "x:y", "header trimming and duplicates");
    require(parser.content() == body, "binary body");

    packet = "RTSP/1.0 404 Not Found\r\nCSeq:1\r\n\r\n";
    parser.parse(packet.data(), packet.size());
    require(parser.status() == "404" && parser.statusStr() == "Not Found" && parser.params().empty(), "RTSP status");
    packet = "GET / HTTP/1.1\r\ninvalid\r\n\r\n";
    try {
        parser.parse(packet.data(), packet.size());
    } catch (const toolkit::AssertFailedException &) {
        return;
    }
    throw runtime_error("invalid header accepted");
}

class Stream : public HttpRequestSplitter {
public:
    vector<string> headers;
    vector<string> bodies;
    ssize_t onRecvHeader(const char *data, size_t len) override {
        headers.emplace_back(data, len);
        return headers.size() == 1 ? 3 : -1;
    }
    void onRecvContent(const char *data, size_t len) override { bodies.emplace_back(data, len); }
};

void feed(HttpRequestSplitter &splitter, string data) {
    data.push_back('#');
    splitter.input(&data[0], data.size() - 1);
    require(data.back() == '#', "sentinel not restored");
}

void testStream() {
    Stream stream;
    feed(stream, "POST / HTTP/1.1\r\n\r");
    require(stream.headers.empty() && stream.remainDataSize(), "partial header");
    feed(stream, "\na");
    require(stream.headers.size() == 1 && stream.bodies.empty() && stream.remainDataSize() == 1, "partial body");
    feed(stream, "bcGET / HTTP/1.1\r\n\r\nd");
    feed(stream, "ef");
    require(stream.headers.size() == 2 && stream.bodies == vector<string>({ "abc", "d", "ef" }), "callback framing");
    require(!stream.remainDataSize(), "stream must not cache content");

    vector<string> chunks;
    HttpChunkedSplitter chunked([&](const char *p, size_t n) { chunks.emplace_back(p, n); });
    feed(chunked, "3;ext\r\nab");
    require(chunks.empty(), "partial chunk");
    feed(chunked, "c\r\n0\r\n\r\n");
    require(chunks == vector<string>({ "abc", "" }), "chunk callback or terminator");
    size_t len = 0;
    require(zlm_http_chunk_size("A;tag\r\n", 7, 10, &len) == 0 && len == 10, "chunk size with extension");
    require(zlm_http_chunk_size("b", 1, 10, &len) == ZLM_ERR_BUF_SMALL && len == 10, "chunk size over limit");
    require(zlm_http_chunk_size("+1", 2, 10, &len) == ZLM_ERR_BAD_ARGS, "invalid chunk size");
}

void testUrl() {
    require(strCoding::UrlEncodePath("a/b +?#") == "a/b%20+?#", "path encoding");
    require(strCoding::UrlDecodePath("%2f%3F%00+%ZZ") == "%2f%3F%00+%ZZ", "reserved path bytes");
    require(strCoding::UrlEncodeComponent("a/b +?#") == "a%2Fb%20%2B%3F%23", "component encoding");
    require(strCoding::UrlDecodeComponent("+%2B%00%FE%FF") == string(" +\0\xfe%FF", 7), "binary component");
    require(strCoding::UrlEncodeUserOrPass("u:p@a/+?") == "u%3Ap%40a%2F+%3F", "user info encoding");
    require(strCoding::UrlDecodeUserOrPass("a+b%2F%00") == "a+b/%00", "user info decoding");
}

void testSdp() {
    const string sdp = "v=0\r\nignored\n m=audio 9 RTP/AVP 111 0 \n"
                       "a=rtpmap:0 PCMU/8000\r\na=rtpmap:111 opus/48000/2\r\na=rtpmap:111 opus/48000/2\r\n"
                       "a=fmtp:111\r\na=control:track:audio\r\na=ssrc:1001 cname:source\r\n"
                       "a=candidate:1 1 UDP 2130706431 192.0.2.1 60000 typ host";
    auto audio = SdpParser(sdp).getTrack(TrackAudio);
    require(audio && audio->_codec == "opus" && audio->_channel == 2 && audio->_samplerate == 48000, "RTSP mapping");
    require(audio->_control == "track:audio" && audio->_pt == 111 && audio->_attr.count("rtpmap") == 3, "RTSP payload selection");
#ifdef ENABLE_WEBRTC
    RtcSessionSdp rtc;
    rtc.parse(sdp);
    require(rtc.medias.size() == 1, "WebRTC media section");
    auto &media = rtc.medias.front();
    auto codecs = media.getAllItem<SdpAttrRtpMap>('a', "rtpmap");
    require(codecs.size() == 2 && codecs[0].channel == 1 && codecs[1].channel == 2, "WebRTC codec and deduplication");
    auto fmtp = media.getAllItem<SdpAttrFmtp>('a', "fmtp");
    require(fmtp.size() == 1 && fmtp[0].fmtp.empty(), "empty fmtp");
    auto sources = media.getAllItem<SdpAttrSSRC>('a', "ssrc");
    require(sources.size() == 1 && sources[0].ssrc == 1001 && sources[0].attribute_value == "source", "SSRC");
    auto candidates = media.getAllItem<SdpAttrCandidate>('a', "candidate");
    require(candidates.size() == 1 && candidates[0].address == "192.0.2.1" && candidates[0].port == 60000, "candidate");
#endif
}

} // namespace

int main() {
    try {
        testParser();
        testStream();
        testUrl();
        testSdp();
    } catch (const exception &ex) {
        cerr << "test_rust_text: " << ex.what() << endl;
        return 1;
    }
    return 0;
}

#endif
