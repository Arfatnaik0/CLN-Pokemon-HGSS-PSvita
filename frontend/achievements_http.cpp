// Modified 2026 for PS Vita port (libcurl + mbedTLS HTTPS backend with embedded root CA bundle).
// RetroAchievements' internet requests (achievements.cpp), each platform its own way:
//   Windows  WinHTTP, part of Windows (nothing more to ship)
//   Linux    the system's libcurl, opened when first needed (every desktop Linux and SteamOS has
//            it; without it achievements say so, and the game plays as ever)
//   Android  Java's HttpURLConnection through JNI (the NDK has no TLS of its own)
//   Mac, iOS achievements_http_apple.mm (NSURLSession)
//   Switch   devkitPro's libcurl over libnx's sockets
#include <string>
#include <cstdio>
#include "net_http.h"

#if defined(_WIN32)
#include <windows.h>
#include <winhttp.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#include <mutex>
#elif defined(__ANDROID__)
#include <jni.h>
#include <SDL.h>
#elif defined(__SWITCH__)
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <switch.h>
#include <curl/curl.h>
#elif defined(__vita__)
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <vector>
#include <psp2/sysmodule.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <curl/curl.h>
#endif

namespace SwitchPlatform { void ExitTrace(const char* step); }
namespace Achievements
{

#if defined(_WIN32)

const char* SystemName() { return "Windows"; }
bool Available() { return true; }

static std::wstring Wide(const std::string& s)
{
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

bool HttpRequest(const HttpCall& call, int& status, std::string& body, std::string& error)
{
    const std::string& url = call.url;
    const std::string& post = call.body;
    const std::string& userAgent = call.userAgent;
    const std::wstring wurl = Wide(url);
    URL_COMPONENTS parts = {};
    parts.dwStructSize = sizeof parts;
    wchar_t host[256] = {}, path[4096] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 4096;
    wchar_t extra[4096] = {};
    parts.lpszExtraInfo = extra;
    parts.dwExtraInfoLength = 4096;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &parts)) { error = "bad address"; return false; }
    const std::wstring target = std::wstring(path) + extra;
    const bool https = parts.nScheme == INTERNET_SCHEME_HTTPS;

    HINTERNET session = WinHttpOpen(Wide(userAgent).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) // (Windows before 8.1: no automatic proxy)
        session = WinHttpOpen(Wide(userAgent).c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { error = "no internet access (WinHttpOpen)"; return false; }
    WinHttpSetTimeouts(session, 10000, 10000, (int)call.timeout * 1000, (int)call.timeout * 1000);
    bool ok = false;
    HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, Wide(call.method).c_str(), target.c_str(), nullptr,
                                                     WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                     https ? WINHTTP_FLAG_SECURE : 0)
                                : nullptr;
    if (request)
    {
        std::wstring header;
        for (const std::string& h : call.headers) header += Wide(h) + L"\r\n";
        if (WinHttpSendRequest(request, header.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : header.c_str(), (DWORD)-1L,
                               post.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)post.data(), (DWORD)post.size(),
                               (DWORD)post.size(), 0) &&
            WinHttpReceiveResponse(request, nullptr))
        {
            DWORD code = 0, size = sizeof code;
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &code, &size, WINHTTP_NO_HEADER_INDEX);
            status = (int)code;
            body.clear();
            for (;;)
            {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(request, &avail) || avail == 0) break;
                if (body.size() + avail > call.limit) break;
                const size_t at = body.size();
                body.resize(at + avail);
                DWORD got = 0;
                if (!WinHttpReadData(request, &body[at], avail, &got)) { body.resize(at); break; }
                body.resize(at + got);
            }
            ok = true;
        }
        else
            error = "no connection (WinHTTP error " + std::to_string(GetLastError()) + ")";
    }
    else
        error = "no connection (WinHTTP error " + std::to_string(GetLastError()) + ")";
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return ok;
}

// RetroAchievements' requests: a GET, or a POST of a form, as before.
static HttpCall PostCall(const std::string& url, const std::string& post, const std::string& contentType,
                         const std::string& userAgent, long timeout)
{
    HttpCall c;
    c.method = post.empty() ? "GET" : "POST";
    c.url = url;
    if (!post.empty()) c.headers.push_back("Content-Type: " + contentType);
    c.body = post;
    c.userAgent = userAgent;
    c.timeout = timeout;
    c.limit = 512u << 20;
    return c;
}

bool HttpPost(const std::string& url, const std::string& post, const std::string& contentType,
              const std::string& userAgent, int& status, std::string& body, std::string& error)
{
    return HttpRequest(PostCall(url, post, contentType, userAgent, 30), status, body, error);
}

// (The updater's download, updater.cpp: WinHTTP's time limits are for each step, not the whole.)
bool HttpDownload(const std::string& url, const std::string& userAgent, int& status, std::string& body, std::string& error)
{
    return HttpRequest(PostCall(url, "", "", userAgent, 30), status, body, error);
}

#elif defined(__linux__) && !defined(__ANDROID__)

const char* SystemName() { return "Linux"; }
bool Available() { return true; }

namespace
{
// The few parts of libcurl used, by their numbers in curl.h (stable since libcurl 7).
enum
{
    CURLOPT_WRITEDATA = 10001, CURLOPT_URL = 10002, CURLOPT_POSTFIELDS = 10015, CURLOPT_USERAGENT = 10018,
    CURLOPT_HTTPHEADER = 10023, CURLOPT_WRITEFUNCTION = 20011, CURLOPT_TIMEOUT = 13, CURLOPT_FOLLOWLOCATION = 52,
    CURLOPT_POSTFIELDSIZE = 60, CURLOPT_NOSIGNAL = 99, CURLOPT_CONNECTTIMEOUT = 78, CURLOPT_CUSTOMREQUEST = 10036,
    CURLINFO_RESPONSE_CODE = 0x200002, CURL_GLOBAL_DEFAULT = 3,
};
struct Curl
{
    void* lib = nullptr;
    int (*global_init)(long) = nullptr;
    void* (*easy_init)() = nullptr;
    int (*easy_setopt)(void*, int, ...) = nullptr;
    int (*easy_perform)(void*) = nullptr;
    int (*easy_getinfo)(void*, int, ...) = nullptr;
    void (*easy_cleanup)(void*) = nullptr;
    const char* (*easy_strerror)(int) = nullptr;
    void* (*slist_append)(void*, const char*) = nullptr;
    void (*slist_free_all)(void*) = nullptr;
};
Curl g_curl;
bool g_curlTried = false;
std::mutex g_curlMutex;

bool LoadCurl()
{
    std::lock_guard<std::mutex> lock(g_curlMutex);
    if (g_curlTried) return g_curl.lib != nullptr;
    g_curlTried = true;
    for (const char* name : { "libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so" })
        if ((g_curl.lib = dlopen(name, RTLD_NOW | RTLD_LOCAL)) != nullptr) break;
    if (!g_curl.lib) return false;
    auto get = [](const char* n) { return dlsym(g_curl.lib, n); };
    g_curl.global_init = (int (*)(long))get("curl_global_init");
    g_curl.easy_init = (void* (*)())get("curl_easy_init");
    g_curl.easy_setopt = (int (*)(void*, int, ...))get("curl_easy_setopt");
    g_curl.easy_perform = (int (*)(void*))get("curl_easy_perform");
    g_curl.easy_getinfo = (int (*)(void*, int, ...))get("curl_easy_getinfo");
    g_curl.easy_cleanup = (void (*)(void*))get("curl_easy_cleanup");
    g_curl.easy_strerror = (const char* (*)(int))get("curl_easy_strerror");
    g_curl.slist_append = (void* (*)(void*, const char*))get("curl_slist_append");
    g_curl.slist_free_all = (void (*)(void*))get("curl_slist_free_all");
    if (!g_curl.global_init || !g_curl.easy_init || !g_curl.easy_setopt || !g_curl.easy_perform || !g_curl.easy_getinfo ||
        !g_curl.easy_cleanup || !g_curl.slist_append || !g_curl.slist_free_all)
    {
        dlclose(g_curl.lib);
        g_curl.lib = nullptr;
        return false;
    }
    g_curl.global_init(CURL_GLOBAL_DEFAULT);
    return true;
}

size_t Write(char* data, size_t size, size_t n, void* user)
{
    static_cast<std::string*>(user)->append(data, size * n);
    return size * n;
}
}

bool HttpRequest(const HttpCall& call, int& status, std::string& body, std::string& error)
{
    const std::string& url = call.url;
    const std::string& post = call.body;
    const std::string& userAgent = call.userAgent;
    const long timeout = call.timeout;
    if (!LoadCurl()) { error = "libcurl not found (install curl to go online)"; return false; }
    void* c = g_curl.easy_init();
    if (!c) { error = "curl_easy_init failed"; return false; }
    body.clear();
    void* headers = nullptr;
    g_curl.easy_setopt(c, CURLOPT_URL, url.c_str());
    g_curl.easy_setopt(c, CURLOPT_USERAGENT, userAgent.c_str());
    g_curl.easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    g_curl.easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    g_curl.easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    g_curl.easy_setopt(c, CURLOPT_TIMEOUT, timeout);
    g_curl.easy_setopt(c, CURLOPT_WRITEFUNCTION, (size_t (*)(char*, size_t, size_t, void*))Write);
    g_curl.easy_setopt(c, CURLOPT_WRITEDATA, (void*)&body);
    for (const std::string& h : call.headers) headers = g_curl.slist_append(headers, h.c_str());
    if (headers) g_curl.easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    const bool sends = !post.empty() || call.method == "POST" || call.method == "PUT" || call.method == "PATCH";
    if (sends)
    {
        g_curl.easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)post.size());
        g_curl.easy_setopt(c, CURLOPT_POSTFIELDS, post.data());
    }
    if (call.method != (sends ? "POST" : "GET")) g_curl.easy_setopt(c, CURLOPT_CUSTOMREQUEST, call.method.c_str());
    const int res = g_curl.easy_perform(c);
    if (body.size() > call.limit) body.resize(call.limit);
    long code = 0;
    if (res == 0) g_curl.easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    else error = g_curl.easy_strerror ? g_curl.easy_strerror(res) : "curl error " + std::to_string(res);
    if (headers) g_curl.slist_free_all(headers);
    g_curl.easy_cleanup(c);
    status = (int)code;
    return res == 0;
}

static HttpCall PostCall(const std::string& url, const std::string& post, const std::string& contentType,
                         const std::string& userAgent, long timeout)
{
    HttpCall c;
    c.method = post.empty() ? "GET" : "POST";
    c.url = url;
    if (!post.empty()) c.headers.push_back("Content-Type: " + contentType);
    c.body = post;
    c.userAgent = userAgent;
    c.timeout = timeout;
    c.limit = 512u << 20;
    return c;
}

bool HttpPost(const std::string& url, const std::string& post, const std::string& contentType,
              const std::string& userAgent, int& status, std::string& body, std::string& error)
{
    return HttpRequest(PostCall(url, post, contentType, userAgent, 30L), status, body, error);
}

// (The updater's download, updater.cpp: a whole program, which may take minutes.)
bool HttpDownload(const std::string& url, const std::string& userAgent, int& status, std::string& body, std::string& error)
{
    return HttpRequest(PostCall(url, "", "", userAgent, 900L), status, body, error);
}

#elif defined(__ANDROID__)

const char* SystemName() { return "Android"; }
bool Available() { return true; }

bool HttpRequest(const HttpCall& call, int& status, std::string& body, std::string& error)
{
    const std::string& url = call.url;
    const std::string& post = call.body;
    const std::string& userAgent = call.userAgent;
    // (SDL attaches this thread, the requests' own, to Java and detaches it when it ends.)
    JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();
    if (!env) { error = "no Java"; return false; }
    if (env->PushLocalFrame(64) != 0) { env->ExceptionClear(); error = "no Java memory"; return false; }
    std::string javaError; // (what Java said went wrong, for game.log)
    auto failed = [&]() {
        if (!env->ExceptionCheck()) return false;
        jthrowable e = env->ExceptionOccurred();
        env->ExceptionClear();
        jclass objClass = env->FindClass("java/lang/Object");
        jstring text = objClass ? (jstring)env->CallObjectMethod(e, env->GetMethodID(objClass, "toString", "()Ljava/lang/String;")) : nullptr;
        if (env->ExceptionCheck()) env->ExceptionClear();
        else if (text)
        {
            const char* c = env->GetStringUTFChars(text, nullptr);
            if (c)
            {
                javaError = c;
                env->ReleaseStringUTFChars(text, c);
            }
        }
        return true;
    };
    auto jstr = [&](const std::string& t) { return env->NewStringUTF(t.c_str()); };
    bool ok = false;
    do
    {
        jclass urlClass = env->FindClass("java/net/URL");
        jclass connClass = env->FindClass("java/net/HttpURLConnection");
        jclass inClass = env->FindClass("java/io/InputStream");
        jclass outClass = env->FindClass("java/io/OutputStream");
        if (failed() || !urlClass || !connClass || !inClass || !outClass) break;
        jobject u = env->NewObject(urlClass, env->GetMethodID(urlClass, "<init>", "(Ljava/lang/String;)V"), jstr(url));
        if (failed() || !u) { error = "bad address " + javaError; break; }
        jobject conn = env->CallObjectMethod(u, env->GetMethodID(urlClass, "openConnection", "()Ljava/net/URLConnection;"));
        if (failed() || !conn) break;
        env->CallVoidMethod(conn, env->GetMethodID(connClass, "setConnectTimeout", "(I)V"), 10000);
        env->CallVoidMethod(conn, env->GetMethodID(connClass, "setReadTimeout", "(I)V"), (jint)(call.timeout * 1000));
        const jmethodID prop = env->GetMethodID(connClass, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V");
        env->CallVoidMethod(conn, prop, jstr("User-Agent"), jstr(userAgent));
        if (failed()) break;
        for (const std::string& h : call.headers)
        {
            const size_t colon = h.find(':');
            if (colon == std::string::npos) continue;
            size_t v = colon + 1;
            while (v < h.size() && h[v] == ' ') v++;
            env->CallVoidMethod(conn, prop, jstr(h.substr(0, colon)), jstr(h.substr(v)));
        }
        if (failed()) break;
        const jmethodID setMethod = env->GetMethodID(connClass, "setRequestMethod", "(Ljava/lang/String;)V");
        env->CallVoidMethod(conn, setMethod, jstr(call.method));
        if (failed())
        {
            // (A method this Android's HttpURLConnection does not know, PATCH on some: sent as a
            // POST that tells the server which it is, as Google's servers understand.)
            env->CallVoidMethod(conn, setMethod, jstr("POST"));
            env->CallVoidMethod(conn, prop, jstr("X-HTTP-Method-Override"), jstr(call.method));
            if (failed()) break;
        }
        const bool sends = !post.empty() || call.method == "POST" || call.method == "PUT" || call.method == "PATCH";
        if (sends)
        {
            env->CallVoidMethod(conn, env->GetMethodID(connClass, "setDoOutput", "(Z)V"), JNI_TRUE);
            if (failed()) break;
            jobject out = env->CallObjectMethod(conn, env->GetMethodID(connClass, "getOutputStream", "()Ljava/io/OutputStream;"));
            if (failed() || !out) break;
            jbyteArray data = env->NewByteArray((jsize)post.size());
            env->SetByteArrayRegion(data, 0, (jsize)post.size(), (const jbyte*)post.data());
            env->CallVoidMethod(out, env->GetMethodID(outClass, "write", "([B)V"), data);
            env->CallVoidMethod(out, env->GetMethodID(outClass, "close", "()V"));
            if (failed()) break;
        }
        const jint code = env->CallIntMethod(conn, env->GetMethodID(connClass, "getResponseCode", "()I"));
        if (failed()) break;
        // (An error's body comes on the error stream: the server explains a wrong password there.)
        jobject in = env->CallObjectMethod(conn, env->GetMethodID(connClass, code >= 400 ? "getErrorStream" : "getInputStream",
                                                                  "()Ljava/io/InputStream;"));
        if (failed()) break;
        body.clear();
        if (in)
        {
            const jmethodID read = env->GetMethodID(inClass, "read", "([BII)I");
            jbyteArray buf = env->NewByteArray(8192);
            while (body.size() < call.limit)
            {
                const jint n = env->CallIntMethod(in, read, buf, 0, 8192);
                if (failed() || n < 0) break;
                const size_t at = body.size();
                body.resize(at + n);
                env->GetByteArrayRegion(buf, 0, n, (jbyte*)&body[at]);
            }
            env->CallVoidMethod(in, env->GetMethodID(inClass, "close", "()V"));
            failed();
        }
        env->CallVoidMethod(conn, env->GetMethodID(connClass, "disconnect", "()V"));
        failed();
        status = (int)code;
        ok = true;
    } while (false);
    if (!ok && error.empty()) error = javaError.empty() ? "no connection" : "no connection (" + javaError + ")";
    env->PopLocalFrame(nullptr);
    return ok;
}

bool HttpPost(const std::string& url, const std::string& post, const std::string& contentType,
              const std::string& userAgent, int& status, std::string& body, std::string& error)
{
    HttpCall c;
    c.method = post.empty() ? "GET" : "POST";
    c.url = url;
    if (!post.empty()) c.headers.push_back("Content-Type: " + contentType);
    c.body = post;
    c.userAgent = userAgent;
    c.limit = 8u << 20;
    return HttpRequest(c, status, body, error);
}

#elif defined(__SWITCH__)

const char* SystemName() { return "Nintendo Switch"; }
bool Available() { return true; }

namespace
{
std::once_flag g_curlInit;
bool g_curlOk = false;
bool g_socketsOpen = false;
std::atomic<bool> g_stop{ false };
std::atomic<int> g_busy{ 0 }; // (transfers going on now)

int Progress(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return g_stop ? 1 : 0;
}

// Stop requests before releasing the network. Both atexit (when registration succeeds)
// and libnx's final shutdown hook can call this, so an unopened/closed network is a no-op.
void CloseNetwork()
{
    if (!g_socketsOpen) return;
    g_stop = true;
    ::SwitchPlatform::ExitTrace("network: closing");
    // (Transfers end at once with g_stop; curl is cleaned up when none is left, else left be.)
    for (int i = 0; i < 200 && g_busy > 0; i++) svcSleepThread(10000000ULL);
    if (g_busy == 0 && g_curlOk) { curl_global_cleanup(); g_curlOk = false; ::SwitchPlatform::ExitTrace("network: curl cleaned up"); }
    socketExit();
    g_socketsOpen = false;
    ::SwitchPlatform::ExitTrace("network: closed");
}

// The console's network, opened once for everything that uses it (RetroAchievements, cloud saves,
// trades: hub_link.cpp) and closed as the program ends (CloseNetwork). Opened twice it fails, and
// left open the next .nro never starts.
bool OpenNetworkOnce()
{
    std::call_once(g_curlInit, [] {
        if (R_FAILED(socketInitializeDefault())) return;
        g_socketsOpen = true;
        g_curlOk = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
        // devkitPro's newlib can reject this once its 32 slots are full. Keep
        // early cleanup when possible, but userAppExit must be the backstop.
        const int registered = atexit(CloseNetwork);
        fprintf(stderr, "[network] exit callback registration %d; libnx shutdown fallback enabled\n", registered);
    });
    return g_curlOk;
}


struct Sink
{
    std::string* body;
    size_t limit;
};
size_t Write(char* data, size_t size, size_t count, void* user)
{
    Sink* out = (Sink*)user;
    if (out->body->size() + size * count > out->limit) return 0;
    out->body->append(data, size * count);
    return size * count;
}

bool Request(const HttpCall& call, int& status, std::string& body, std::string& error)
{
    const std::string& url = call.url;
    const std::string& post = call.body;
    const std::string& userAgent = call.userAgent;
    const long timeout = call.timeout;
    const size_t limit = call.limit;
    // The console's network (libnx's sockets), started the first time it is needed and closed
    // as the program ends. It must be closed: the Homebrew Menu's loader starts the next .nro
    // (the game chosen, the list again, a new version) in this same process, and with the
    // sockets left open that start never came (a black screen).
    OpenNetworkOnce();
    if (!g_curlOk) { error = "no network (sockets)"; return false; }
    struct Busy { Busy() { g_busy++; } ~Busy() { g_busy--; } } busy;
    if (g_stop) { error = "stopped"; return false; }
    CURL* c = curl_easy_init();
    if (!c) { error = "no curl"; return false; }
    curl_slist* headers = nullptr;
    for (const std::string& h : call.headers) headers = curl_slist_append(headers, h.c_str());
    body.clear();
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_USERAGENT, userAgent.c_str());
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout);
    const bool sends = !post.empty() || call.method == "POST" || call.method == "PUT" || call.method == "PATCH";
    if (sends)
    {
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)post.size());
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, post.data());
    }
    if (call.method != (sends ? "POST" : "GET")) curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, call.method.c_str());
    if (headers) curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    Sink sink = { &body, limit };
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, Write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, Progress);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    const CURLcode res = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (res != CURLE_OK) error = std::string("no connection (") + curl_easy_strerror(res) + ")";
    if (headers) curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    status = (int)code;
    return res == CURLE_OK;
}
}

static HttpCall PostCall(const std::string& url, const std::string& post, const std::string& contentType,
                         const std::string& userAgent, long timeout, size_t limit)
{
    HttpCall c;
    c.method = post.empty() ? "GET" : "POST";
    c.url = url;
    if (!post.empty()) c.headers.push_back("Content-Type: " + contentType);
    c.body = post;
    c.userAgent = userAgent;
    c.timeout = timeout;
    c.limit = limit;
    return c;
}

bool HttpRequest(const HttpCall& call, int& status, std::string& body, std::string& error)
{
    return Request(call, status, body, error);
}

bool HttpPost(const std::string& url, const std::string& post, const std::string& contentType,
              const std::string& userAgent, int& status, std::string& body, std::string& error)
{
    return Request(PostCall(url, post, contentType, userAgent, 30L, 8u << 20), status, body, error);
}

// (The updater's download, updater.cpp: the whole program, which may take minutes.)
bool HttpDownload(const std::string& url, const std::string& userAgent, int& status, std::string& body, std::string& error)
{
    return Request(PostCall(url, "", "", userAgent, 900L, 512u << 20), status, body, error);
}

// (While on, a transfer going on another thread ends at once, failing, and none starts.)
void HttpStop(bool on)
{
    g_stop = on;
}

bool EnsureNetwork() { return OpenNetworkOnce(); }
void ShutdownNetwork() { CloseNetwork(); }

#elif defined(__vita__)
#include "vita_ca_bundle.h"

const char* SystemName() { return "PS Vita"; }
bool Available() { return true; }

namespace
{
std::mutex g_vitaNetMtx;
std::mutex g_vitaCurlMtx;
std::atomic<bool> g_vitaStop{false};
std::atomic<int> g_vitaBusy{0};
bool g_vitaNetUp = false;
bool g_vitaModulesLoaded = false;
bool g_vitaNetInit = false;
bool g_vitaNetCtlInit = false;
bool g_vitaCurlInit = false;
void* g_vitaNetMem = nullptr;
CURL* g_vitaCurl = nullptr;
constexpr size_t kVitaNetPoolSize = 256u * 1024u;

bool OpenVitaNetworkOnce(std::string& error, bool acquireBusy = false)
{
    std::lock_guard<std::mutex> lock(g_vitaNetMtx);
    if (acquireBusy && g_vitaStop.load()) { error = "stopped"; return false; }
    if (g_vitaNetUp)
    {
        if (acquireBusy) g_vitaBusy++;
        return true;
    }
    if (!g_vitaModulesLoaded)
    {
        sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
        g_vitaModulesLoaded = true;
    }
    if (!g_vitaNetInit)
    {
        int r = sceNetShowNetstat();
        if (r == (int)SCE_NET_ERROR_ENOTINIT)
        {
            g_vitaNetMem = malloc(kVitaNetPoolSize);
            if (!g_vitaNetMem) { error = "out of memory for SceNet"; return false; }
            SceNetInitParam param{};
            param.memory = g_vitaNetMem;
            param.size = (int)kVitaNetPoolSize;
            param.flags = 0;
            r = sceNetInit(&param);
            if (r < 0)
            {
                free(g_vitaNetMem);
                g_vitaNetMem = nullptr;
                char buf[64];
                snprintf(buf, sizeof(buf), "sceNetInit failed (0x%08X)", (unsigned)r);
                error = buf;
                return false;
            }
            g_vitaNetInit = true;
        }
    }
    if (!g_vitaNetCtlInit)
    {
        const int r = sceNetCtlInit();
        if (r >= 0) g_vitaNetCtlInit = true;
    }
    if (!g_vitaCurlInit)
    {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        {
            error = "curl_global_init failed";
            return false;
        }
        g_vitaCurlInit = true;
    }
    g_vitaNetUp = true;
    if (acquireBusy) g_vitaBusy++;
    return true;
}

void CloseVitaNetwork()
{
    g_vitaStop = true;
    for (int i = 0; i < 100 && g_vitaBusy.load() > 0; i++)
        sceKernelDelayThread(10000);
    std::lock_guard<std::mutex> lock(g_vitaNetMtx);
    if (!g_vitaNetUp) return;
    // Never tear down libcurl/SceNet or free g_vitaNetMem while a request is still in flight;
    // process exit will reclaim the resources safely without risking UAF.
    if (g_vitaBusy.load() > 0) return;
    {
        std::lock_guard<std::mutex> curlLock(g_vitaCurlMtx);
        if (g_vitaCurl) { curl_easy_cleanup(g_vitaCurl); g_vitaCurl = nullptr; }
    }
    if (g_vitaCurlInit) { curl_global_cleanup(); g_vitaCurlInit = false; }
    if (g_vitaNetCtlInit) { sceNetCtlTerm(); g_vitaNetCtlInit = false; }
    if (g_vitaNetInit) { sceNetTerm(); g_vitaNetInit = false; }
    if (g_vitaNetMem) { free(g_vitaNetMem); g_vitaNetMem = nullptr; }
    g_vitaNetUp = false;
}

struct VitaSink
{
    std::string* body;
    size_t limit;
};

size_t VitaCurlWrite(char* data, size_t size, size_t count, void* user)
{
    VitaSink* out = static_cast<VitaSink*>(user);
    const size_t total = size * count;
    if (out->body->size() + total > out->limit) return 0;
    out->body->append(data, total);
    return total;
}

int VitaCurlProgress(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return g_vitaStop.load() ? 1 : 0;
}

bool VitaRequest(const HttpCall& call, int& status, std::string& body, std::string& error)
{
    status = 0;
    body.clear();
    if (g_vitaStop.load()) { error = "stopped"; return false; }
    if (!OpenVitaNetworkOnce(error, true)) return false;

    struct BusyGuard { ~BusyGuard() { g_vitaBusy--; } } busy;
    if (g_vitaStop.load()) { error = "stopped"; return false; }

    int netState = SCE_NETCTL_STATE_DISCONNECTED;
    if (sceNetCtlInetGetState(&netState) >= 0 && netState != SCE_NETCTL_STATE_CONNECTED)
    {
        error = "Wi-Fi not connected";
        return false;
    }

    // Serialize & reuse a persistent CURL handle to keep TCP + TLS 1.3 connections alive
    // across login2 -> achievementsets -> startsession (avoids ~2s/request software TLS handshakes).
    std::lock_guard<std::mutex> curlLock(g_vitaCurlMtx);
    if (!g_vitaCurl) g_vitaCurl = curl_easy_init();
    if (!g_vitaCurl) { error = "curl_easy_init failed"; return false; }
    CURL* c = g_vitaCurl;
    curl_easy_reset(c);

    curl_slist* headers = nullptr;
    for (const std::string& h : call.headers)
        headers = curl_slist_append(headers, h.c_str());

    const char* ua = call.userAgent.empty() ? "Pokemon-Fulldex" : call.userAgent.c_str();
    curl_easy_setopt(c, CURLOPT_URL, call.url.c_str());
    curl_easy_setopt(c, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, call.timeout > 0 ? call.timeout : 30L);
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 16384L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    // Enable gzip/deflate decompression (-lz) to cut large achievementsets JSON payloads ~8-10x.
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    // Verify TLS peer + hostname against our embedded public root CA bundle (GTS/ISRG/DigiCert).
    curl_blob caBlob = {};
    caBlob.data = (void*)kVitaCaBundlePem;
    caBlob.len = sizeof(kVitaCaBundlePem) - 1;
    caBlob.flags = CURL_BLOB_NOCOPY;
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &caBlob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);

    const bool sends = !call.body.empty() || call.method == "POST" || call.method == "PUT" || call.method == "PATCH";
    if (sends)
    {
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)call.body.size());
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, call.body.data());
    }
    if (call.method != (sends ? "POST" : "GET"))
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, call.method.c_str());
    if (headers) curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);

    VitaSink sink = { &body, call.limit };
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, VitaCurlWrite);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, VitaCurlProgress);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);

    const uint64_t t0 = sceKernelGetProcessTimeWide();
    const CURLcode res = curl_easy_perform(c);
    const unsigned ms = (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000u);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (res != CURLE_OK)
    {
        error = std::string("no connection (") + curl_easy_strerror(res) + ")";
        // Drop potentially wedged socket so next call starts fresh.
        curl_easy_cleanup(g_vitaCurl);
        g_vitaCurl = nullptr;
    }
    // Extract redacted action tag (r=...) from POST/URL for game.log diagnostics (never logs tokens/passwords).
    std::string action = "get";
    const size_t rp = call.body.find("r=");
    if (rp != std::string::npos)
    {
        const size_t amp = call.body.find('&', rp + 2);
        action = call.body.substr(rp + 2, amp == std::string::npos ? std::string::npos : amp - (rp + 2));
    }
    fprintf(stderr, "[achievements] http r=%s res=%d status=%ld bytes=%u ms=%u\n",
            action.c_str(), (int)res, code, (unsigned)body.size(), ms);
    fflush(stderr);

    if (headers) curl_slist_free_all(headers);
    status = (int)code;
    return res == CURLE_OK;
}
}

static HttpCall VitaPostCall(const std::string& url, const std::string& post, const std::string& contentType,
                             const std::string& userAgent, long timeout, size_t limit)
{
    HttpCall c;
    c.method = post.empty() ? "GET" : "POST";
    c.url = url;
    if (!post.empty() && !contentType.empty()) c.headers.push_back("Content-Type: " + contentType);
    c.body = post;
    c.userAgent = userAgent;
    c.timeout = timeout;
    c.limit = limit;
    return c;
}

bool HttpRequest(const HttpCall& call, int& status, std::string& body, std::string& error)
{
    return VitaRequest(call, status, body, error);
}

bool HttpPost(const std::string& url, const std::string& post, const std::string& contentType,
              const std::string& userAgent, int& status, std::string& body, std::string& error)
{
    return VitaRequest(VitaPostCall(url, post, contentType, userAgent, 30L, 8u << 20), status, body, error);
}

bool HttpDownload(const std::string& url, const std::string& userAgent, int& status, std::string& body, std::string& error)
{
    return VitaRequest(VitaPostCall(url, "", "", userAgent, 120L, 16u << 20), status, body, error);
}

void HttpStop(bool on) { g_vitaStop = on; }
bool EnsureNetwork()
{
    std::string err;
    return OpenVitaNetworkOnce(err);
}
void ShutdownNetwork() { CloseVitaNetwork(); }

#elif defined(__APPLE__)

// (achievements_http_apple.mm)

#else

const char* SystemName() { return "Unknown"; }
bool Available() { return false; }

bool HttpPost(const std::string&, const std::string&, const std::string&, const std::string&, int&, std::string&,
              std::string& error)
{
    error = "not in this version";
    return false;
}

bool HttpRequest(const HttpCall&, int&, std::string&, std::string& error)
{
    error = "not in this version";
    return false;
}

#endif

}
