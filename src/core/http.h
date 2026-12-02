#pragma once
#include "core/base.h"

namespace bd {

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string contentType;
    int timeoutMs = 20000;
    bool followRedirect = true;
    bool insecureTls   = true;     // bilidown 原版就不校验证书
    bool noProxy       = true;     // 原版 Go 版本显式禁代理
};

struct HttpResponse {
    bool ok = false;               // HTTP 2xx 且无传输错误
    int status = 0;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string error;
    std::string finalUrl;
    std::string headerValue(std::string_view name) const;
    std::string contentType() const { return headerValue("content-type"); }
};

HttpResponse httpPerform(const HttpRequest& req);

// 便捷封装（默认带 B站 Referer/UA/Cookie）
HttpResponse httpGet(const std::string& url, const std::string& cookie = {});
HttpResponse httpGetJson(const std::string& url, const std::string& cookie = {});

void httpGlobalCookie(std::string cookie);   // 线程安全，空串表示清除
std::string httpGlobalCookieSnapshot();

} // namespace bd