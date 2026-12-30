/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <iomanip>
#include "Util/File.h"
#include "Common/Parser.h"
#include "Common/config.h"
#include "Common/strCoding.h"
#include "Record/HlsMediaSource.h"
#include "HttpConst.h"
#include "HttpSession.h"
#include "HttpFileManager.h"
#include "Common/MultiMediaSourceMuxer.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

// hls的播放cookie缓存时间默认60秒，  [AUTO-TRANSLATED:88198dfa]
// The default cache time for the hls playback cookie is 60 seconds.
// 每次访问一次该cookie，那么将重新刷新cookie有效期  [AUTO-TRANSLATED:a1b76209]
// Each time this cookie is accessed, the cookie's validity period will be refreshed.
// 假如播放器在60秒内都未访问该cookie，那么将重新触发hls播放鉴权  [AUTO-TRANSLATED:55000c94]
// If the player does not access the cookie within 60 seconds, the hls playback authentication will be triggered again.
static size_t kHlsCookieSecond = 60;
static size_t kFindSrcIntervalSecond = 3;
static const string kCookieName = "ZLM_HTTP_COOKIE";
static const string kHlsSuffix = "/hls.m3u8";
static const string kHlsFMP4Suffix = "/hls.fmp4.m3u8";
// dash mpd请求后缀, 它与hls.fmp4共用同一个MediaSource与fmp4分片
// Dash mpd request suffix, it shares the hls.fmp4 media source and fmp4 segments
static const string kDashSuffix = "/dash.mpd";

struct HttpCookieAttachment {
    // 是否已经查找到过MediaSource  [AUTO-TRANSLATED:b5b9922a]
    // Whether the MediaSource has been found
    bool _find_src = false;
    // 查找MediaSource计时  [AUTO-TRANSLATED:39904ba9]
    // MediaSource search timing
    Ticker _find_src_ticker;
    // cookie生效作用域，本cookie只对该目录下的文件生效  [AUTO-TRANSLATED:7a59ad9a]
    // Cookie effective scope, this cookie only takes effect for files under this directory
    string _path;
    // 上次鉴权失败信息,为空则上次鉴权成功  [AUTO-TRANSLATED:de48b753]
    // Last authentication failure information, empty means last authentication succeeded
    string _err_msg;
    // hls文件根目录
    string _hls_root_path;
    // hls/dash鉴权绑定的协议类型与流四元组，防止跨类型或跨流复用cookie
    // Schema and stream tuple bound during HLS/DASH authentication to prevent cross-type or cross-stream cookie reuse
    string _hls_schema;
    MediaTuple _hls_tuple;
    // hls直播时的其他一些信息，主要用于播放器个数计数以及流量计数  [AUTO-TRANSLATED:790de53a]
    // Other information during hls live broadcast, mainly used for player count and traffic count
    HlsCookieData::Ptr _hls_data;
};

static HttpCookieAttachment *getCookieAttach(const HttpServerCookie::Ptr &cookie) {
    return cookie ? cookie->findAttach<HttpCookieAttachment>() : nullptr;
}

static bool isHlsPlaylistSchema(const MediaInfo &media_info) {
    return media_info.schema == HLS_SCHEMA || media_info.schema == HLS_FMP4_SCHEMA;
}

string HttpFileManager::normalizeCookiePath(string path) {
    // 授权目录统一以'/'结尾，避免"/pub"之类前缀误命中"/pub_secret"
    // Normalize the authorized directory with a trailing '/' so "/pub" cannot match "/pub_secret".
    if (!path.empty() && path.back() != '/') {
        path.push_back('/');
    }
    return path;
}

bool HttpFileManager::isCookiePathMatch(const string &path, const string &cookie_path) {
    // 兼容历史cookie：未记录授权目录时保持原有全局生效语义
    // Keep the legacy global-scope behavior for cookies without a recorded path.
    if (cookie_path.empty()) {
        return true;
    }
    if (path == cookie_path) {
        return true;
    }
    if (path.size() <= cookie_path.size()) {
        return false;
    }
    return path.compare(0, cookie_path.size(), cookie_path) == 0 &&
           (cookie_path.back() == '/' || path[cookie_path.size()] == '/');
}

bool HttpFileManager::hasValidHlsData(const std::shared_ptr<HttpServerCookie> &cookie) {
    auto *attach = getCookieAttach(cookie);
    return attach && static_cast<bool>(attach->_hls_data);
}

bool HttpFileManager::canReuseCookie(const std::shared_ptr<HttpServerCookie> &cookie, const string &path, const MediaInfo &media_info) {
    auto *attach = getCookieAttach(cookie);
    if (!attach) {
        return false;
    }
    if (!isCookiePathMatch(path, attach->_path)) {
        return false;
    }
    if (isHlsPlaylistSchema(media_info)) {
        // HLS/DASH播放列表请求仅允许复用由emitHlsPlayed签发且绑定同一协议与媒体流的cookie，
        // 禁止将普通HTTP文件cookie(attach->_hls_data为空)或父级/其他流的HLS cookie复用于播放列表请求。
        // HLS/DASH playlist requests may only reuse cookies issued by emitHlsPlayed for the same schema and stream;
        // regular HTTP file cookies (null attach->_hls_data) and parent or cross-stream HLS cookies must not be reused.
        if (!attach->_hls_data) {
            return false;
        }
        return attach->_hls_schema == media_info.schema && equalMediaTuple(attach->_hls_tuple, media_info);
    }
    return true;
}

string HttpFileManager::makeScopedCookieUid(const string &uid, const MediaInfo &media_info) {
    if (uid.empty() || !isHlsPlaylistSchema(media_info)) {
        return uid;
    }
    // 使用HTTP请求行参数中不可能出现的空格作为域隔离前缀，并以长度前缀编码协议与流四元组，
    // 防止静态HTTP与各路HLS/DASH会话在HttpCookieManager中共享同一UID桶而互相驱逐。
    // Prefix with a space (impossible in HTTP request-target query params) and length-prefix schema + MediaTuple
    // so static HTTP and distinct HLS/DASH streams occupy isolated UID buckets without evicting one another.
    stringstream ss;
    ss << "hls "
       << media_info.schema.size() << ":" << media_info.schema << ";"
       << media_info.vhost.size() << ":" << media_info.vhost << ";"
       << media_info.app.size() << ":" << media_info.app << ";"
       << media_info.stream.size() << ":" << media_info.stream << ";"
       << uid;
    return ss.str();
}

const string &HttpFileManager::getContentType(const char *name) {
    return HttpConst::getHttpContentType(name);
}

namespace {
class UInt128 {
public:
    UInt128() = default;

    UInt128(const struct sockaddr_storage &storage) {
        _family = storage.ss_family;
        memset(_bytes, 0, 16);
        switch (storage.ss_family) {
            case AF_INET: {
                memcpy(_bytes, &(reinterpret_cast<const struct sockaddr_in &>(storage).sin_addr), 4);
                break;
            }
            case AF_INET6: {
                memcpy(_bytes, &(reinterpret_cast<const struct sockaddr_in6 &>(storage).sin6_addr), 16);
                break;
            }
            default: CHECK(false, "Invalid socket family"); break;
        }
    }

    bool operator==(const UInt128 &that) const { return _family == that._family && !memcmp(_bytes, that._bytes, 16); }

    bool operator<=(const UInt128 &that) const { return *this < that || *this == that; }

    bool operator>=(const UInt128 &that) const { return *this > that || *this == that; }

    bool operator>(const UInt128 &that) const { return that < *this; }

    bool operator<(const UInt128 &that) const {
        auto sz = _family == AF_INET ? 4 : 16;
        for (int i = 0; i < sz; ++i) {
            if (_bytes[i] < that._bytes[i]) {
                return true;
            } else if (_bytes[i] > that._bytes[i]) {
                return false;
            }
        }
        return false;
    }

    operator bool() const { return _family != -1; }

    bool same_type(const UInt128 &that) const { return _family == that._family; }

private:
    int _family = -1;
    uint8_t _bytes[16];
};

}

static UInt128 get_ip_uint64(const std::string &ip) {
    try {
        return UInt128(SockUtil::make_sockaddr(ip.data(), 0));
    } catch (std::exception &ex) {
        WarnL << ex.what();
    }
    return UInt128();
}

bool HttpFileManager::isIPAllowed(const std::string &ip) {
    using IPRangs = std::vector<std::pair<UInt128 /*min_ip*/, UInt128 /*max_ip*/>>;
    GET_CONFIG_FUNC(IPRangs, allow_ip_range, Http::kAllowIPRange, [](const string &str) -> IPRangs {
        IPRangs ret;
        auto vec = split(str, ",");
        for (auto &item : vec) {
            if (trim(item).empty()) {
                continue;
            }
            auto range = split(item, "-");
            if (range.size() == 2) {
                auto ip_min = get_ip_uint64(trim(range[0]));
                auto ip_max = get_ip_uint64(trim(range[1]));
                if (ip_min && ip_max && ip_min.same_type(ip_max)) {
                    ret.emplace_back(ip_min, ip_max);
                } else {
                    WarnL << "Invalid ip range or family: " << item;
                }
            } else if (range.size() == 1) {
                auto ip = get_ip_uint64(trim(range[0]));
                if (ip) {
                    ret.emplace_back(ip, ip);
                } else {
                    WarnL << "Invalid ip: " << item;
                }
            } else {
                WarnL << "Invalid ip range: " << item;
            }
        }
        return ret;
    });

    if (allow_ip_range.empty()) {
        return true;
    }
    auto ip_int = get_ip_uint64(ip);
    for (auto &range : allow_ip_range) {
        if (ip_int.same_type(range.first) && ip_int >= range.first && ip_int <= range.second) {
            return true;
        }
    }
    return false;
}

static std::string fileName(const string &dir, const string &path) {
    auto ret = path.substr(dir.size());
    if (ret.front() == '/') {
        ret.erase(0, 1);
    }
    return ret;
}

static string searchIndexFile(const string &dir) {
    std::string ret;
    static set<std::string, StrCaseCompare> indexSet = { "index.html", "index.htm" };
    File::scanDir(dir, [&](const string &path, bool is_dir) {
        if (is_dir) {
            return true;
        }
        auto name = fileName(dir, path);
        if (indexSet.find(name) == indexSet.end()) {
            return true;
        }
        ret = std::move(name);
        return false;
    });
    return ret;
}

static bool makeFolderMenu(const string &httpPath, const string &strFullPath, string &strRet) {
    GET_CONFIG(bool, dirMenu, Http::kDirMenu);
    if (!dirMenu) {
        // 不允许浏览文件夹  [AUTO-TRANSLATED:a0c30a94]
        // Not allowed to browse folders
        return false;
    }
    string strPathPrefix(strFullPath);
    // url后缀有没有'/'访问文件夹，处理逻辑不一致  [AUTO-TRANSLATED:39c6a933]
    // Whether the url suffix has '/' to access the folder, the processing logic is inconsistent
    string last_dir_name;
    if (strPathPrefix.back() == '/') {
        strPathPrefix.pop_back();
    } else {
        last_dir_name = split(strPathPrefix, "/").back();
    }

    if (!File::is_dir(strPathPrefix)) {
        return false;
    }
    stringstream ss;
    ss << "<html>\r\n"
          "<head>\r\n"
          "<title>File Index</title>\r\n"
          "</head>\r\n"
          "<body>\r\n"
          "<h1>Index of ";

    ss << httpPath;
    ss << "</h1>\r\n";
    if (httpPath != "/") {
        ss << "<li><a href=\"";
        ss << "/";
        ss << "\">";
        ss << "root";
        ss << "</a></li>\r\n";

        ss << "<li><a href=\"";
        if (!last_dir_name.empty()) {
            ss << "./";
        } else {
            ss << "../";
        }
        ss << "\">";
        ss << "../";
        ss << "</a></li>\r\n";
    }

    multimap<string/*url name*/, std::pair<string/*note name*/, string/*file path*/> > file_map;
    File::scanDir(strPathPrefix, [&](const std::string &path, bool isDir) {
        auto name = fileName(strPathPrefix, path);
        file_map.emplace(strCoding::UrlEncodePath(name), std::make_pair(name, path));
        return true;
    });
    // 如果是root目录，添加虚拟目录  [AUTO-TRANSLATED:3149d7f9]
    // If it is the root directory, add a virtual directory
    if (httpPath == "/") {
        GET_CONFIG_FUNC(StrCaseMap, virtualPathMap, Http::kVirtualPath, [](const string &str) {
            return Parser::parseArgs(str, ";", ",");
        });
        for (auto &pr : virtualPathMap) {
            file_map.emplace(pr.first, std::make_pair(string("virtual path: ") + pr.first, File::absolutePath("", pr.second)));
        }
    }
    int i = 0;
    for (auto &pr :file_map) {
        auto &strAbsolutePath = pr.second.second;
        bool isDir = File::is_dir(strAbsolutePath);
        ss << "<li><span>" << i++ << "</span>\t";
        ss << "<a href=\"";
        // 路径链接地址  [AUTO-TRANSLATED:33bc5f41]
        // Path link address
        if (!last_dir_name.empty()) {
            ss << last_dir_name << "/" << pr.first;
        } else {
            ss << pr.first;
        }

        if (isDir) {
            ss << "/";
        }
        ss << "\">";
        // 路径名称  [AUTO-TRANSLATED:4dae8790]
        // Path name
        ss << pr.second.first;
        if (isDir) {
            ss << "/</a></li>\r\n";
            continue;
        }
        // 是文件  [AUTO-TRANSLATED:70473f2f]
        // It's a file
        auto fileSize = File::fileSize(strAbsolutePath);
        if (fileSize < 1024) {
            ss << " (" << fileSize << "B)" << endl;
        } else if (fileSize < 1024 * 1024) {
            ss << fixed << setprecision(2) << " (" << fileSize / 1024.0 << "KB)";
        } else if (fileSize < 1024 * 1024 * 1024) {
            ss << fixed << setprecision(2) << " (" << (fileSize >> 10) / 1024.0 << "MB)";
        } else {
            ss << fixed << setprecision(2) << " (" << (fileSize >> 20) / 1024.0 << "GB)";
        }
        ss << "</a></li>\r\n";
    }
    ss << "<ul>\r\n";
    ss << "</ul>\r\n</body></html>";
    ss.str().swap(strRet);
    return true;
}

// 拦截hls的播放请求  [AUTO-TRANSLATED:dd1bbeec]
// Intercept the hls playback request
static bool emitHlsPlayed(const Parser &parser, const MediaInfo &media_info, const HttpSession::HttpAccessPathInvoker &invoker,Session &sender){
    // 访问的hls.m3u8结尾，我们转换成kBroadcastMediaPlayed事件  [AUTO-TRANSLATED:b7a67c84]
    // The hls.m3u8 ending of the access, we convert it to the kBroadcastMediaPlayed event
    Broadcast::AuthInvoker auth_invoker = [invoker](const string &err) {
        // cookie有效期为kHlsCookieSecond  [AUTO-TRANSLATED:a0026dcd]
        // The cookie validity period is kHlsCookieSecond
        invoker(err, "", kHlsCookieSecond);
    };
    bool flag = NOTICE_EMIT(BroadcastMediaPlayedArgs, Broadcast::kBroadcastMediaPlayed, media_info, auth_invoker, sender);
    if (!flag) {
        // 未开启鉴权，那么允许播放  [AUTO-TRANSLATED:077feed1]
        // Authentication is not enabled, so playback is allowed
        auth_invoker("");
    }
    return flag;
}

static string getFilePath(const Parser &parser, const MediaInfo &media_info, Session *sender, const string &customRootPath = "");

static std::string getUidFromParams(const string &params) {
    return params;
}

static bool isHlsSegmentPath(const string &path) {
    return end_with(path, ".ts") || end_with(path, ".m4s") || end_with(path, "/init.mp4")
        || end_with(path, ".fmp4") || end_with(path, ".aac") || end_with(path, ".key");
}

static string resolveHlsFilePath(const Parser &parser, const MediaInfo &media_info, const string &hls_root_path) {
    if (hls_root_path.empty()) {
        return "";
    }
    try {
        return getFilePath(parser, media_info, nullptr, hls_root_path);
    } catch (const std::exception &) {
        return "";
    }
}

static bool shouldPreferHlsCookieForPath(
    const Parser &parser, const MediaInfo &media_info, const string &file_path, const string &path,
    const HttpServerCookie::Ptr &hls_cookie, const HttpServerCookie::Ptr &static_cookie) {
    auto *hls_attach = getCookieAttach(hls_cookie);
    if (!hls_attach || !hls_attach->_hls_data || !hls_attach->_err_msg.empty()) {
        return false;
    }
    if (!HttpFileManager::isCookiePathMatch(path, hls_attach->_path)) {
        return false;
    }
    auto hls_file_path = resolveHlsFilePath(parser, media_info, hls_attach->_hls_root_path);
    if (!hls_file_path.empty() && hls_file_path != file_path) {
        // 外部hls_save_path生效时，按目标文件实际所属根目录区分HLS分片与静态HTTP文件
        // When an external hls_save_path is active, disambiguate HLS segments from static files by root existence.
        if (File::fileExist(hls_file_path)) {
            return true;
        }
        if (File::fileExist(file_path)) {
            return false;
        }
    }
    bool static_reusable = static_cookie && HttpFileManager::canReuseCookie(static_cookie, path, media_info);
    if (!static_reusable) {
        return !static_cookie || isHlsSegmentPath(path);
    }
    return isHlsSegmentPath(path);
}

static HttpServerCookie::Ptr findHlsCookieByUid(const string &uid, const string &path, const MediaInfo &media_info) {
    if (uid.empty() || media_info.app.empty() || media_info.stream.empty()) {
        return nullptr;
    }
    const bool prefer_ts = end_with(path, ".ts");
    const char *schemas[2] = { prefer_ts ? HLS_SCHEMA : HLS_FMP4_SCHEMA, prefer_ts ? HLS_FMP4_SCHEMA : HLS_SCHEMA };

    MediaInfo candidate = media_info;
    // 从最深目录前缀向父目录逐级查找匹配的活跃HLS/DASH会话，确保嵌套子流优先于父流且严格遵守路径分量边界
    // Walk directory prefixes from deepest to shallowest so nested streams take precedence over parent streams
    // while preserving path-component boundaries.
    for (size_t pos = media_info.stream.rfind('/'); pos != string::npos;
         pos = (pos > 0) ? media_info.stream.rfind('/', pos - 1) : string::npos) {
        if (pos == 0) {
            break;
        }
        candidate.stream = media_info.stream.substr(0, pos);
        for (size_t i = 0; i < 2; ++i) {
            candidate.schema = schemas[i];
            auto scoped_uid = HttpFileManager::makeScopedCookieUid(uid, candidate);
            auto hls_cookie = HttpCookieManager::Instance().getCookieByUid(kCookieName, scoped_uid);
            auto *attach = getCookieAttach(hls_cookie);
            if (!attach || !attach->_hls_data || !attach->_err_msg.empty()) {
                continue;
            }
            if (!HttpFileManager::isCookiePathMatch(path, attach->_path)) {
                continue;
            }
            return hls_cookie;
        }
    }
    return nullptr;
}

static HttpServerCookie::Ptr getCookieFromHeader(
    const Parser &parser, const string &path, const MediaInfo &media_info, const string &file_path, bool is_hls, bool is_dir) {
    const auto &headers = parser.getHeader();
    auto it = headers.find("Cookie");
    if (it == headers.end() || it->second.empty()) {
        return nullptr;
    }

    // 同一浏览器在不同Path下可能同时携带多个同名ZLM_HTTP_COOKIE，逐个解析以精确匹配当前请求作用域
    // A browser may send multiple ZLM_HTTP_COOKIE pairs from overlapping Path scopes; inspect all of them
    // so the cookie matching the current request scope is selected regardless of header ordering.
    vector<HttpServerCookie::Ptr> candidates;
    const string &cookie_header = it->second;
    size_t start = 0;
    while (start < cookie_header.size()) {
        size_t semi = cookie_header.find(';', start);
        size_t len = (semi == string::npos) ? (cookie_header.size() - start) : (semi - start);
        string item = trim(cookie_header.substr(start, len));
        size_t eq = item.find('=');
        if (eq != string::npos) {
            string name = trim(item.substr(0, eq));
            string value = trim(item.substr(eq + 1));
            if (name == kCookieName && !value.empty()) {
                auto c = HttpCookieManager::Instance().getCookie(kCookieName, value);
                if (c) {
                    candidates.emplace_back(std::move(c));
                }
            }
        }
        if (semi == string::npos) {
            break;
        }
        start = semi + 1;
    }

    if (candidates.empty()) {
        return nullptr;
    }

    if (is_hls) {
        HttpServerCookie::Ptr negative_match;
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (!HttpFileManager::canReuseCookie(candidates[i], path, media_info)) {
                continue;
            }
            auto *attach = getCookieAttach(candidates[i]);
            if (attach && attach->_err_msg.empty()) {
                return candidates[i];
            }
            if (!negative_match) {
                negative_match = candidates[i];
            }
        }
        // 请求头携带的均是普通HTTP文件cookie或其他流的HLS cookie，忽略而不删除，交由?uid=或emitHlsPlayed处理
        // None of the Cookie header entries match this HLS/DASH stream/schema; ignore without deleting them.
        return negative_match;
    }

    if (candidates.size() == 1) {
        return candidates[0];
    }

    // 非播放列表请求携带多个同名Cookie时，按目录匹配度、协议倾向及外置HLS根路径归属择优
    // For non-playlist requests carrying multiple ZLM_HTTP_COOKIE values, pick the best matching reusable
    // cookie by path specificity, segment schema affinity, and static vs. external HLS root ownership.
    const string preferred_schema = end_with(path, ".ts") ? HLS_SCHEMA : HLS_FMP4_SCHEMA;
    HttpServerCookie::Ptr best_static;
    size_t best_static_path_len = 0;
    HttpServerCookie::Ptr best_hls;
    size_t best_hls_path_len = 0;
    bool best_hls_schema_match = false;
    for (size_t i = 0; i < candidates.size(); ++i) {
        auto &c = candidates[i];
        if (!HttpFileManager::canReuseCookie(c, path, media_info)) {
            continue;
        }
        auto *attach = getCookieAttach(c);
        if (!attach) {
            continue;
        }
        if (attach->_hls_data) {
            if (attach->_err_msg.empty() && !is_dir) {
                bool schema_match = (attach->_hls_schema == preferred_schema);
                if (!best_hls || attach->_path.size() > best_hls_path_len
                    || (attach->_path.size() == best_hls_path_len && schema_match && !best_hls_schema_match)) {
                    best_hls = c;
                    best_hls_path_len = attach->_path.size();
                    best_hls_schema_match = schema_match;
                }
            }
        } else {
            if (!best_static || attach->_path.size() > best_static_path_len) {
                best_static = c;
                best_static_path_len = attach->_path.size();
            }
        }
    }

    if (best_hls && shouldPreferHlsCookieForPath(parser, media_info, file_path, path, best_hls, best_static)) {
        return best_hls;
    }
    if (best_static) {
        return best_static;
    }
    if (best_hls) {
        return best_hls;
    }
    return candidates[0];
}

/**
 * 判断http客户端是否有权限访问文件的逻辑步骤
 * 1、根据http请求头查找cookie，找到进入步骤3
 * 2、根据http url参数查找cookie，如果还是未找到cookie则进入步骤5
 * 3、cookie标记是否有权限访问文件，如果有权限，直接返回文件
 * 4、cookie中记录的url参数是否跟本次url参数一致，如果一致直接返回客户端错误码
 * 5、触发kBroadcastHttpAccess事件
 * The logical steps to determine whether the http client has permission to access the file
 * 1. Find the cookie according to the http request header, find it and enter step 3
 * 2. Find the cookie according to the http url parameter, if the cookie is still not found, enter step 5
 * 3. Whether the cookie mark has permission to access the file, if it has permission, return the file directly
 * 4. Whether the url parameter recorded in the cookie is consistent with the current url parameter, if it is consistent, return the client error code directly
 * 5. Trigger the kBroadcastHttpAccess event
 
 * [AUTO-TRANSLATED:dfc0f15f]
 */
static void canAccessPath(Session &sender, const Parser &parser, const MediaInfo &media_info, const std::string &file_path, bool is_dir,
                          const function<void(const string &err_msg, const HttpServerCookie::Ptr &cookie)> &callback) {
    // 获取用户唯一id  [AUTO-TRANSLATED:5b1cf4bf]
    // Get the user's unique id
    auto uid = getUidFromParams(parser.params());
    auto path = parser.url();
    bool is_hls = isHlsPlaylistSchema(media_info);
    auto cookie_uid = is_hls ? HttpFileManager::makeScopedCookieUid(uid, media_info) : uid;

    // 先根据http头中的cookie字段获取cookie  [AUTO-TRANSLATED:155cf682]
    // First get the cookie according to the cookie field in the http header
    HttpServerCookie::Ptr cookie = getCookieFromHeader(parser, path, media_info, file_path, is_hls, is_dir);
    // 是否需要更新cookie  [AUTO-TRANSLATED:b95121d5]
    // Whether to update the cookie
    bool update_cookie = false;
    if (!cookie && !uid.empty()) {
        // 客户端请求中无可用cookie,再根据该用户的用户id获取cookie  [AUTO-TRANSLATED:42cb8ade]
        // No usable cookie in the client request header, look up the cookie by user id
        if (is_hls) {
            cookie = HttpCookieManager::Instance().getCookieByUid(kCookieName, cookie_uid);
        } else {
            auto static_cookie = HttpCookieManager::Instance().getCookieByUid(kCookieName, uid);
            auto hls_cookie = is_dir ? nullptr : findHlsCookieByUid(uid, path, media_info);
            if (shouldPreferHlsCookieForPath(parser, media_info, file_path, path, hls_cookie, static_cookie)) {
                cookie = hls_cookie;
            } else {
                cookie = static_cookie;
            }
        }
        update_cookie = true;
    } else if (cookie && !is_hls && !is_dir && !uid.empty()) {
        // 非播放列表请求头返回非HLS静态cookie且URL带有uid时：
        // 若该静态头cookie可复用（含负向401拒绝缓存），仅当作用域HLS/DASH会话拥有独立外置hls_save_path
        // 且目标文件实际存在于该外置路径时才切换，避免按文件后缀误覆盖HTTP根目录静态鉴权结果；
        // 若静态头cookie不可复用，则按常规优先级判断是否切换为作用域HLS/DASH会话。
        // When a non-playlist request carries a non-HLS static Cookie header alongside ?uid=:
        // if that static cookie is reusable for this path (including a cached 401 denial), only switch to a
        // scoped HLS/DASH session when it points to a distinct external hls_save_path where the file exists,
        // so filename suffix heuristics never override HTTP-root static auth results; otherwise use normal preference.
        auto *header_attach = getCookieAttach(cookie);
        if (!header_attach || !header_attach->_hls_data) {
            auto hls_cookie = findHlsCookieByUid(uid, path, media_info);
            if (HttpFileManager::canReuseCookie(cookie, path, media_info)) {
                auto *hls_attach = getCookieAttach(hls_cookie);
                auto hls_file_path = hls_attach ? resolveHlsFilePath(parser, media_info, hls_attach->_hls_root_path) : string();
                if (!hls_file_path.empty() && hls_file_path != file_path
                    && File::fileExist(hls_file_path) && !File::is_dir(hls_file_path)) {
                    cookie = hls_cookie;
                    update_cookie = true;
                }
            } else if (shouldPreferHlsCookieForPath(parser, media_info, file_path, path, hls_cookie, cookie)) {
                cookie = hls_cookie;
                update_cookie = true;
            }
        }
    }

    if (cookie) {
        auto *attach = getCookieAttach(cookie);
        if (HttpFileManager::canReuseCookie(cookie, path, media_info)) {
            // 上次cookie是限定本目录且类型匹配
            // The cached cookie matches both the directory scope and request type
            if (attach->_err_msg.empty()) {
                // 上次鉴权成功  [AUTO-TRANSLATED:1a23f781]
                // Last authentication succeeded
                if (attach->_hls_data) {
                    // 如果播放的是hls，那么刷新hls的cookie(获取ts文件也会刷新)  [AUTO-TRANSLATED:02acac59]
                    // If the playback is hls, then refresh the hls cookie (getting the ts file will also refresh)
                    cookie->updateTime();
                    update_cookie = true;
                }
                callback("", update_cookie ? cookie : nullptr);
                return;
            }
            // 上次鉴权失败，但是如果url参数发生变更，那么也重新鉴权下  [AUTO-TRANSLATED:df9bd345]
            // Last authentication failed, but if the url parameter changes, then re-authenticate
            if (parser.params().empty() || cookie_uid == cookie->getUid()) {
                // url参数未变，或者本来就没有url参数，那么判断本次请求为重复请求，无访问权限  [AUTO-TRANSLATED:f46b4fca]
                // The url parameter has not changed, or there is no url parameter at all, then determine that the current request is a duplicate request and has no access permission
                callback(attach->_err_msg, update_cookie ? cookie : nullptr);
                return;
            }
            // url参数已变更，旧的失败cookie失效，重新鉴权
            // URL parameters changed, invalidate the cached failure cookie and re-authenticate
            HttpCookieManager::Instance().delCookie(cookie);
        } else if (!attach || !is_hls || (attach->_hls_data && attach->_hls_schema == media_info.schema && equalMediaTuple(attach->_hls_tuple, media_info))) {
            // 附加数据缺失或同类型cookie目录不匹配，使旧cookie失效并重新鉴权；
            // 若是HLS请求遇到普通HTTP cookie或其他流的HLS cookie，保留不误删。
            // Invalidate cookies with missing attachments or same-type scope mismatches;
            // keep cross-type or other-stream cookies intact.
            HttpCookieManager::Instance().delCookie(cookie);
        }
    }

    weak_ptr<Session> weak_session = static_pointer_cast<Session>(sender.shared_from_this());

    // 该用户从来未获取过cookie，这个时候我们广播是否允许该用户访问该http目录  [AUTO-TRANSLATED:8f4b3dd2]
    // This user has never obtained a cookie, at this time we broadcast whether to allow this user to access this http directory
    HttpSession::HttpAccessPathInvoker accessPathInvoker = [callback, cookie_uid, path, is_dir, is_hls, media_info, weak_session]
            (const string &err_msg, const string &cookie_path_in, int life_second) {
        auto strong_session = weak_session.lock();
        if (!strong_session) {
            // http客户端已经断开，不需要回复  [AUTO-TRANSLATED:9a252e21]
            // The http client has disconnected and does not need to reply
            return;
        }
        HttpServerCookie::Ptr cookie;
        if (life_second) {
            // 本次鉴权设置了有效期，我们把鉴权结果缓存在cookie中  [AUTO-TRANSLATED:5a12f48e]
            // This authentication has an expiration date, we cache the authentication result in the cookie
            string cookie_path = cookie_path_in;
            if (cookie_path.empty()) {
                // 如果未设置鉴权目录，那么我们采用当前目录  [AUTO-TRANSLATED:701ada2d]
                // If no authentication directory is set, we use the current directory
                cookie_path = is_dir ? path : path.substr(0, path.rfind("/") + 1);
            }

            auto attach = std::make_shared<HttpCookieAttachment>();
            // 授权路径统一补齐目录分隔符，避免同前缀兄弟目录越权
            // Normalize the authorized path with a trailing '/' to prevent sibling-prefix bypass.
            // 记录用户能访问的路径  [AUTO-TRANSLATED:80a2ba33]
            // Record the paths that the user can access
            attach->_path = HttpFileManager::normalizeCookiePath(cookie_path);
            // 记录能否访问  [AUTO-TRANSLATED:972f6fc5]
            // Record whether access is allowed
            attach->_err_msg = err_msg;
            if (is_hls) {
                // hls相关信息  [AUTO-TRANSLATED:37893a71]
                // hls related information
                attach->_hls_schema = media_info.schema;
                attach->_hls_tuple = media_info;
                attach->_hls_data = std::make_shared<HlsCookieData>(media_info, strong_session);
            }
            toolkit::Any any;
            any.set(std::move(attach));
            callback(err_msg, HttpCookieManager::Instance().addCookie(kCookieName, cookie_uid, life_second, std::move(any)));
        } else {
            callback(err_msg, nullptr);
        }
    };

    if (is_hls) {
        // 是hls的播放鉴权,拦截之  [AUTO-TRANSLATED:c5ba86bb]
        // This is hls playback authentication, intercept it
        emitHlsPlayed(parser, media_info, accessPathInvoker, sender);
        return;
    }

    // 事件未被拦截，则认为是http下载请求  [AUTO-TRANSLATED:7d449ccc]
    // The event was not intercepted, it is considered an http download request
    bool flag = NOTICE_EMIT(BroadcastHttpAccessArgs, Broadcast::kBroadcastHttpAccess, parser, path, file_path, is_dir, accessPathInvoker, sender);
    if (!flag) {
        // 此事件无人监听，我们默认都有权限访问  [AUTO-TRANSLATED:e1524c0f]
        // No one is listening to this event, we assume that everyone has permission to access it by default
        callback("", nullptr);
    }
}

/**
 * 发送404 Not Found
 * Send 404 Not Found
 
 * [AUTO-TRANSLATED:1297f2e7]
 */
static void sendNotFound(const HttpFileManager::invoker &cb) {
    GET_CONFIG(string, notFound, Http::kNotFound);
    cb(404, "text/html", StrCaseMap(), std::make_shared<HttpStringBody>(notFound));
}

/**
 * 拼接文件路径
 * Concatenate the file path
 
 * [AUTO-TRANSLATED:cf6f5c53]
 */
static string pathCat(const string &a, const string &b){
    if (a.back() == '/') {
        return a + b;
    }
    return a + '/' + b;
}

/**
 * 访问文件
 * @param sender 事件触发者
 * @param parser http请求
 * @param media_info http url信息
 * @param file_path 文件绝对路径
 * @param cb 回调对象
 * Access the file
 * @param sender Event trigger
 * @param parser http request
 * @param media_info http url information
 * @param file_path Absolute file path
 * @param cb Callback object

 * [AUTO-TRANSLATED:2d840fe6]
 */
static void accessFile(Session &sender, const Parser &parser, const MediaInfo &media_info, const string &file_path, const HttpFileManager::invoker &cb) {
    bool is_dash = end_with(file_path, kDashSuffix);
    bool is_hls = is_dash || end_with(file_path, kHlsSuffix) || end_with(file_path, kHlsFMP4Suffix);
    if (is_hls) {
        // hls或dash，那么移除掉后缀获取真实的stream_id并且修改协议为HLS  [AUTO-TRANSLATED:94b5818a]
        // hls or dash, then remove the suffix to get the real stream_id and change the protocol to HLS
        if (end_with(file_path, kHlsSuffix)) {
            const_cast<string &>(media_info.schema) = HLS_SCHEMA;
            replace(const_cast<string &>(media_info.stream), kHlsSuffix, "");
        } else {
            // dash共用hls.fmp4的MediaSource
            // Dash shares the hls.fmp4 media source
            const_cast<string &>(media_info.schema) = HLS_FMP4_SCHEMA;
            if (is_dash) {
                replace(const_cast<string &>(media_info.stream), kDashSuffix, "");
            } else {
                replace(const_cast<string &>(media_info.stream), kHlsFMP4Suffix, "");
            }
        }
    }

    weak_ptr<Session> weakSession = static_pointer_cast<Session>(sender.shared_from_this());
    // 判断是否有权限访问该文件  [AUTO-TRANSLATED:b7f595f5]
    // Determine whether you have permission to access this file
    canAccessPath(sender, parser, media_info, file_path, false, [cb, file_path, parser, is_hls, is_dash, media_info, weakSession](const string &err_msg, const HttpServerCookie::Ptr &cookie) {
        auto strongSession = weakSession.lock();
        if (!strongSession) {
            // http客户端已经断开，不需要回复  [AUTO-TRANSLATED:9a252e21]
            // The http client has disconnected and does not need to reply
            return;
        }
        if (!err_msg.empty()) {
            // 文件鉴权失败  [AUTO-TRANSLATED:0feb8885]
            // File authentication failed
            StrCaseMap headerOut;
            if (auto *attach = getCookieAttach(cookie)) {
                headerOut["Set-Cookie"] = cookie->getCookie(attach->_path);
            }
            cb(401, "text/html", headerOut, std::make_shared<HttpStringBody>(err_msg));
            return;
        }

        auto response_file = [is_hls](const HttpServerCookie::Ptr &cookie, const HttpFileManager::invoker &cb, const string &file_path, const Parser &parser, const string &file_content = "") {
            StrCaseMap httpHeader;
            if (auto *attach = getCookieAttach(cookie)) {
                httpHeader["Set-Cookie"] = cookie->getCookie(attach->_path);
            }
            HttpSession::HttpResponseInvoker invoker = [&](int code, const StrCaseMap &headerOut, const HttpBody::Ptr &body) {
                if (body) {
                    if (auto *attach = getCookieAttach(cookie)) {
                        if (attach->_hls_data) {
                            attach->_hls_data->addByteUsage(body->remainSize());
                        }
                    }
                }
                cb(code, HttpFileManager::getContentType(file_path.data()), headerOut, body);
            };
            GET_CONFIG_FUNC(vector<string>, forbidCacheSuffix, Http::kForbidCacheSuffix, [](const string &str) {
                return split(str, ",");
            });
            bool is_forbid_cache = false;
            for (auto &suffix : forbidCacheSuffix) {
                if (suffix != "" && end_with(file_path, suffix)) {
                    is_forbid_cache = true;
                    break;
                }
            }
            invoker.responseFile(parser.getHeader(), httpHeader, file_content.empty() ? file_path : file_content, !is_hls && !is_forbid_cache, file_content.empty());
        };

        if (auto *attach = getCookieAttach(cookie)) {
            if (!attach->_hls_root_path.empty()) {
                // 强制替换为真实hls路径
                const_cast<std::string &>(file_path) = getFilePath(parser, media_info, nullptr, attach->_hls_root_path);
            }
        }
        if (!is_hls || !cookie) {
            // 不是hls/dash或访问m3u8/mpd文件不带cookie, 直接回复文件或404  [AUTO-TRANSLATED:64e5d19b]
            // Not hls/dash or accessing m3u8/mpd files without cookies, directly reply to the file or 404
            response_file(cookie, cb, file_path, parser);
            if (is_hls) {
                WarnL << "access m3u8/mpd file without cookie:" << file_path;
            }
            return;
        }

        auto *attach = getCookieAttach(cookie);
        if (!attach || !attach->_hls_data) {
            // 防御性校验：HLS/DASH播放列表请求必须具备有效的_hls_data，拒绝空指针解引用或回退读盘绕过鉴权
            // Defensive check: HLS/DASH playlist requests require valid _hls_data; prevent null dereference or disk fallback bypass
            WarnL << "Reject m3u8/mpd access with invalid HLS cookie:" << file_path;
            cb(401, "text/html", StrCaseMap(), std::make_shared<HttpStringBody>("Invalid HLS cookie"));
            return;
        }
        auto src = attach->_hls_data->getMediaSource();
        if (src) {
            // 直接从内存获取m3u8/mpd索引文件(而不是从文件系统)  [AUTO-TRANSLATED:c772e342]
            // Get the m3u8/mpd index file directly from memory (instead of from the file system)
            response_file(cookie, cb, file_path, parser, is_dash ? src->getMpdFile() : src->getIndexFile());
            return;
        }
        if (attach->_find_src && attach->_find_src_ticker.elapsedTime() < kFindSrcIntervalSecond * 1000) {
            // 最近已经查找过MediaSource了，为了防止频繁查找导致占用全局互斥锁的问题，我们尝试直接从磁盘返回hls索引文件  [AUTO-TRANSLATED:a33d5e4d]
            // MediaSource has been searched recently, in order to prevent frequent searches from occupying the global mutex, we try to return the hls index file directly from the disk
            response_file(cookie, cb, file_path, parser);
            return;
        }

        // hls流可能未注册，MediaSource::findAsync可以触发not_found事件，然后再按需推拉流  [AUTO-TRANSLATED:f4acd717]
        // The hls stream may not be registered, MediaSource::findAsync can trigger the not_found event, and then push and pull the stream on demand
        MediaSource::findAsync(media_info, strongSession, [response_file, cookie, cb, file_path, parser, is_dash](const MediaSource::Ptr &src) {
            auto *attach = getCookieAttach(cookie);
            if (!attach || !attach->_hls_data) {
                WarnL << "Reject m3u8/mpd access with invalid HLS cookie:" << file_path;
                cb(401, "text/html", StrCaseMap(), std::make_shared<HttpStringBody>("Invalid HLS cookie"));
                return;
            }
            auto hls = dynamic_pointer_cast<HlsMediaSource>(src);
            if (!hls) {
                // 流不在线  [AUTO-TRANSLATED:5a6a5695]
                // The stream is not online
                response_file(cookie, cb, file_path, parser);
                return;
            }

            attach->_hls_data->setMediaSource(hls);
            // 添加HlsMediaSource的观看人数(HLS是按需生成的，这样可以触发HLS文件的生成)  [AUTO-TRANSLATED:bd98e100]
            // Add the number of viewers of HlsMediaSource (HLS is generated on demand, so this can trigger the generation of HLS files)
            attach->_hls_data->addByteUsage(0);
            // 标记找到MediaSource  [AUTO-TRANSLATED:1e298005]
            // Mark that MediaSource has been found
            attach->_find_src = true;

            // 重置查找MediaSource计时  [AUTO-TRANSLATED:d1e47e07]
            // Reset the MediaSource search timer
            attach->_find_src_ticker.resetTime();

            auto muxer = hls->getMuxer();
            if (muxer) {
                attach->_hls_root_path = muxer->getOption().hls_save_path;
            }
            auto on_index_file = [response_file, file_path, cookie, cb, parser](const string &file) {
                response_file(cookie, cb, file_path, parser, file);
            };
            if (is_dash) {
                // mpd文件可能不存在, 等待dash mpd文件按需生成
                // The mpd file may not exist, wait for the dash mpd file to be generated on demand
                hls->getMpdFile(on_index_file);
            } else {
                // m3u8文件可能不存在, 等待m3u8索引文件按需生成  [AUTO-TRANSLATED:0dbd4df2]
                // The m3u8 file may not exist, wait for the m3u8 index file to be generated on demand
                hls->getIndexFile(on_index_file);
            }
        });
    });
}

static string getFilePath(const Parser &parser,const MediaInfo &media_info, Session *sender, const string &customRootPath) {
    GET_CONFIG(bool, enableVhost, General::kEnableVhost);
    GET_CONFIG(string, httpRootPath, Http::kRootPath);
    GET_CONFIG_FUNC(StrCaseMap, virtualPathMap, Http::kVirtualPath, [](const string &str) {
        return Parser::parseArgs(str, ";", ",");
    });

    auto rootPath = customRootPath.empty() ? httpRootPath : customRootPath;

    string url, path, virtual_app;
    auto it = virtualPathMap.find(media_info.app);
    if (it != virtualPathMap.end()) {
        // 访问的是virtualPath  [AUTO-TRANSLATED:a36c7b20]
        // Accessing virtualPath
        path = it->second;
        url = parser.url().substr(1 + media_info.app.size());
        virtual_app = media_info.app + "/";
    } else {
        // 访问的是rootPath  [AUTO-TRANSLATED:600765f0]
        // Accessing rootPath
        path = rootPath;
        url = parser.url();
    }
    for (auto &ch : url) {
        if (ch == '\\') {
            // 如果url中存在"\"，这种目录是Windows样式的；需要批量转换为标准的"/"; 防止访问目录权限外的文件  [AUTO-TRANSLATED:fd6b5900]
            // If the url contains "\", this directory is in Windows style; it needs to be converted to standard "/" in batches; prevent access to files outside the directory permissions
            ch = '/';
        }
    }
    auto ret = File::absolutePath(enableVhost ? media_info.vhost + url : url, path);
    auto http_root = File::absolutePath(enableVhost ? media_info.vhost + "/" : "/", path);
    if (!start_with(ret, http_root)) {
        // 访问的http文件不得在http根目录之外  [AUTO-TRANSLATED:7d85a8f9]
        // The accessed http file must not be outside the http root directory
        throw std::runtime_error("Attempting to access files outside of the http root directory");
    }
    if (sender) {
        // 替换url，防止返回的目录索引网页被注入非法内容  [AUTO-TRANSLATED:463ad1b1]
        // Replace the url to prevent the returned directory index page from being injected with illegal content
        const_cast<Parser&>(parser).setUrl("/" + virtual_app + ret.substr(http_root.size()));
        NOTICE_EMIT(BroadcastHttpBeforeAccessArgs, Broadcast::kBroadcastHttpBeforeAccess, parser, ret, *sender);
    }
    return ret;
}

/**
 * 访问文件或文件夹
 * @param sender 事件触发者
 * @param parser http请求
 * @param cb 回调对象
 * Access file or folder
 * @param sender Event trigger
 * @param parser http request
 * @param cb Callback object

 * [AUTO-TRANSLATED:a79c824d]
 */
void HttpFileManager::onAccessPath(Session &sender, Parser &parser, const HttpFileManager::invoker &cb) {
    auto fullUrl = "http://" + parser["Host"] + parser.fullUrl();
    MediaInfo media_info(fullUrl);
    auto file_path = getFilePath(parser, media_info, &sender);
    if (file_path.empty()) {
        sendNotFound(cb);
        return;
    }
    // 访问的是文件夹  [AUTO-TRANSLATED:279974bb]
    // Accessing a folder
    if (File::is_dir(file_path)) {
        auto indexFile = searchIndexFile(file_path);
        if (!indexFile.empty()) {
            // 发现该文件夹下有index文件  [AUTO-TRANSLATED:4a697758]
            // Found index file in this folder
            file_path = pathCat(file_path, indexFile);
            if (!File::is_dir(file_path)) {
                // 不是文件夹  [AUTO-TRANSLATED:af893469]
                // Not a folder
                parser.setUrl(pathCat(parser.url(), indexFile));
                accessFile(sender, parser, media_info, file_path, cb);
                return;
            }
        }
        string strMenu;
        // 生成文件夹菜单索引  [AUTO-TRANSLATED:04150cc8]
        // Generate folder menu index
        if (!makeFolderMenu(parser.url(), file_path, strMenu)) {
            // 文件夹不存在  [AUTO-TRANSLATED:a2dc6c89]
            // Folder does not exist
            sendNotFound(cb);
            return;
        }
        // 判断是否有权限访问该目录  [AUTO-TRANSLATED:963d02a6]
        // Determine if there is permission to access this directory
        canAccessPath(sender, parser, media_info, file_path, true, [strMenu, cb](const string &err_msg, const HttpServerCookie::Ptr &cookie) mutable{
            if (!err_msg.empty()) {
                strMenu = err_msg;
            }
            StrCaseMap headerOut;
            if (auto *attach = getCookieAttach(cookie)) {
                headerOut["Set-Cookie"] = cookie->getCookie(attach->_path);
            }
            cb(err_msg.empty() ? 200 : 401, "text/html", headerOut, std::make_shared<HttpStringBody>(strMenu));
        });
        return;
    }

    // 访问的是文件  [AUTO-TRANSLATED:7a400b3c]
    // Accessing a file
    accessFile(sender, parser, media_info, file_path, cb);
};


////////////////////////////////////HttpResponseInvokerImp//////////////////////////////////////

void HttpResponseInvokerImp::operator()(int code, const StrCaseMap &headerOut, const Buffer::Ptr &body) const {
    return operator()(code, headerOut, std::make_shared<HttpBufferBody>(body));
}

void HttpResponseInvokerImp::operator()(int code, const StrCaseMap &headerOut, const HttpBody::Ptr &body) const{
    if (_lambad) {
        _lambad(code, headerOut, body);
    }
}

void HttpResponseInvokerImp::operator()(int code, const StrCaseMap &headerOut, const string &body) const{
    this->operator()(code, headerOut, std::make_shared<HttpStringBody>(body));
}

HttpResponseInvokerImp::HttpResponseInvokerImp(const HttpResponseInvokerImp::HttpResponseInvokerLambda0 &lambda){
    _lambad = lambda;
}

HttpResponseInvokerImp::HttpResponseInvokerImp(const HttpResponseInvokerImp::HttpResponseInvokerLambda1 &lambda){
    if (!lambda) {
        _lambad = nullptr;
        return;
    }
    _lambad = [lambda](int code, const StrCaseMap &headerOut, const HttpBody::Ptr &body) {
        string str;
        if (body && body->remainSize()) {
            str = body->readData(body->remainSize())->toString();
        }
        lambda(code, headerOut, str);
    };
}

void HttpResponseInvokerImp::responseFile(const StrCaseMap &requestHeader,
                                          const StrCaseMap &responseHeader,
                                          const string &file,
                                          bool use_mmap,
                                          bool is_path) const {
    if (!is_path) {
        // file是文件内容  [AUTO-TRANSLATED:61d0be82]
        // file is the file content
        (*this)(200, responseHeader, std::make_shared<HttpStringBody>(file));
        return;
    }

    // file是文件路径  [AUTO-TRANSLATED:28dcac38]
    // file is the file path
    GET_CONFIG(string, charSet, Http::kCharSet);
    StrCaseMap &httpHeader = const_cast<StrCaseMap &>(responseHeader);
    auto fileBody = std::make_shared<HttpFileBody>(file, use_mmap);
    if (fileBody->remainSize() < 0) {
        // 打开文件失败  [AUTO-TRANSLATED:1f0405cb]
        // Failed to open file
        GET_CONFIG(string, notFound, Http::kNotFound);

        auto strContentType = StrPrinter << "text/html; charset=" << charSet << endl;
        httpHeader["Content-Type"] = strContentType;
        (*this)(404, httpHeader, notFound);
        return;
    }

    // 尝试添加Content-Type  [AUTO-TRANSLATED:2c08b371]
    // Try to add Content-Type
    httpHeader.emplace("Content-Type", HttpConst::getHttpContentType(file.data()) + "; charset=" + charSet);

    auto &strRange = const_cast<StrCaseMap &>(requestHeader)["Range"];
    int code = 200;
    if (!strRange.empty()) {
        // 分节下载  [AUTO-TRANSLATED:01920230]
        // Segmented download
        code = 206;
        auto iRangeStart = atoll(findSubString(strRange.data(), "bytes=", "-").data());
        auto iRangeEnd = atoll(findSubString(strRange.data(), "-", nullptr).data());
        auto fileSize = fileBody->remainSize();
        if (iRangeEnd == 0) {
            iRangeEnd = fileSize - 1;
        }
        // 校验范围合法性，防止倒置区间经无符号回绕绕过 setRange 的检查
        if (iRangeStart < 0 || iRangeEnd < iRangeStart || iRangeStart >= fileSize) {
            httpHeader["Content-Range"] = StrPrinter << "bytes */" << fileSize << endl;
            (*this)(416, httpHeader, string());
            return;
        }
        if (iRangeEnd >= fileSize) {
            iRangeEnd = fileSize - 1;
        }
        // 设置文件范围  [AUTO-TRANSLATED:aa51fd28]
        // Set file range
        fileBody->setRange(iRangeStart, iRangeEnd - iRangeStart + 1);
        // 分节下载返回Content-Range头  [AUTO-TRANSLATED:4b78e7b6]
        // Segmented download returns Content-Range header
        httpHeader.emplace("Content-Range", StrPrinter << "bytes " << iRangeStart << "-" << iRangeEnd << "/" << fileSize << endl);
    }

    // 回复文件  [AUTO-TRANSLATED:5d91a916]
    // Reply file
    (*this)(code, httpHeader, fileBody);
}

HttpResponseInvokerImp::operator bool(){
    return _lambad.operator bool();
}


}//namespace mediakit
