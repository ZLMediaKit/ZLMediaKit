/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_HTTPFILEMANAGER_H
#define ZLMEDIAKIT_HTTPFILEMANAGER_H

#include "HttpBody.h"
#include "HttpCookie.h"
#include "Common/Parser.h"
#include "Network/Session.h"
#include "Util/function_traits.h"

namespace mediakit {

class HttpServerCookie;
class MediaInfo;

class HttpResponseInvokerImp{
public:
    typedef std::function<void(int code, const StrCaseMap &headerOut, const HttpBody::Ptr &body)> HttpResponseInvokerLambda0;
    typedef std::function<void(int code, const StrCaseMap &headerOut, const std::string &body)> HttpResponseInvokerLambda1;

    template<typename C>
    HttpResponseInvokerImp(const C &c):HttpResponseInvokerImp(typename toolkit::function_traits<C>::stl_function_type(c)) {}
    HttpResponseInvokerImp(const HttpResponseInvokerLambda0 &lambda);
    HttpResponseInvokerImp(const HttpResponseInvokerLambda1 &lambda);

    void operator()(int code, const StrCaseMap &headerOut, const toolkit::Buffer::Ptr &body) const;
    void operator()(int code, const StrCaseMap &headerOut, const HttpBody::Ptr &body) const;
    void operator()(int code, const StrCaseMap &headerOut, const std::string &body) const;

    void responseFile(const StrCaseMap &requestHeader,const StrCaseMap &responseHeader,const std::string &file, bool use_mmap = true, bool is_path = true) const;
    operator bool();
private:
    HttpResponseInvokerLambda0 _lambad;
};

/**
 * 该对象用于控制http静态文件夹服务器的访问权限
 * This object is used to control access permissions for the http static folder server.
 
 * [AUTO-TRANSLATED:2eb7e5f2]
 */
class HttpFileManager  {
public:
    typedef std::function<void(int code, const std::string &content_type, const StrCaseMap &responseHeader, const HttpBody::Ptr &body)> invoker;

    /**
     * 访问文件或文件夹
     * @param sender 事件触发者
     * @param parser http请求
     * @param cb 回调对象
     * Access files or folders
     * @param sender Event trigger
     * @param parser http request
     * @param cb Callback object
     
     * [AUTO-TRANSLATED:669301a8]
    */
    static void onAccessPath(toolkit::Session &sender, Parser &parser, const invoker &cb);

    /**
     * 获取mime值
     * @param name 文件后缀
     * @return mime值
     * Get mime value
     * @param name File suffix
     * @return mime value
     
     * [AUTO-TRANSLATED:f1d25b59]
     */
    static const std::string &getContentType(const char *name);

    /**
     * 该ip是否再白名单中
     * @param ip 支持ipv4和ipv6
     * Whether this ip is in the whitelist
     * @param ip Supports ipv4 and ipv6
     
     
     * [AUTO-TRANSLATED:4c7756c3]
     */
    static bool isIPAllowed(const std::string &ip);

    /**
     * 将cookie授权目录规范化为以'/'结尾，避免"/pub"与"/pub_secret"这类同前缀目录混淆
     * Normalize the authorized directory with a trailing '/' to avoid confusing "/pub" with "/pub_secret".
     */
    static std::string normalizeCookiePath(std::string path);

    /**
     * 判断请求路径是否落在cookie授权目录内，按路径分量比较而非裸字符串前缀
     * Check whether the request path is inside the cookie scope by path component instead of a raw string prefix.
     */
    static bool isCookiePathMatch(const std::string &path, const std::string &cookie_path);

    /**
     * 判断cookie是否携带有效的HLS会话附加数据(_hls_data非空)
     * Check whether the cookie carries valid HLS session attachment data (non-null _hls_data).
     */
    static bool hasValidHlsData(const std::shared_ptr<HttpServerCookie> &cookie);

    /**
     * 判断缓存的cookie是否可复用于当前请求；HLS/DASH播放列表请求必须绑定有效的_hls_data且匹配同一流与协议
     * Check whether a cached cookie can be reused for the current request; HLS/DASH playlist requests require valid _hls_data bound to the same stream and schema.
     */
    static bool canReuseCookie(const std::shared_ptr<HttpServerCookie> &cookie, const std::string &path, const MediaInfo &media_info);

    /**
     * 按授权作用域生成cookie管理器内部UID键；普通HTTP使用原始uid，HLS/DASH按协议与媒体四元组隔离
     * Build the internal cookie-manager UID key scoped by authorization domain; regular HTTP uses the raw uid,
     * while HLS/DASH scopes by schema and MediaTuple so concurrent sessions do not evict one another.
     */
    static std::string makeScopedCookieUid(const std::string &uid, const MediaInfo &media_info);

private:
    HttpFileManager() = delete;
    ~HttpFileManager() = delete;
};

}


#endif //ZLMEDIAKIT_HTTPFILEMANAGER_H
