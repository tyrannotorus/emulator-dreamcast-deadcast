// Deadcast: libcurl opened at run time, not linked: the H700 handhelds have no libcurl.so.4 and a binary that
// needs it would not start there. On the Brick the device's library is opened as it was linked before. Without
// it every call fails (curl_easy_init gives nullptr) and says why: the Recomp Store's download shows its error.
// The functions Flycast's HTTP client (core/oslib/http_client.cpp) and DeadUI's downloads (ui/src/download.cpp)
// call, under libcurl's own names.
#define CURL_DISABLE_TYPECHECK
#include <curl/curl.h>

#include "log/Log.h"

#include <cstdarg>
#include <dlfcn.h>
#include <mutex>
#include <type_traits>

namespace
{

struct Api
{
	CURLcode (*global_init)(long);
	void (*global_cleanup)();
	CURL *(*easy_init)();
	CURLcode (*easy_setopt)(CURL *, CURLoption, ...);
	CURLcode (*easy_perform)(CURL *);
	void (*easy_cleanup)(CURL *);
	CURLcode (*easy_getinfo)(CURL *, CURLINFO, ...);
	const char *(*easy_strerror)(CURLcode);
	curl_slist *(*slist_append)(curl_slist *, const char *);
	void (*slist_free_all)(curl_slist *);
	curl_mime *(*mime_init)(CURL *);
	void (*mime_free)(curl_mime *);
	curl_mimepart *(*mime_addpart)(curl_mime *);
	CURLcode (*mime_name)(curl_mimepart *, const char *);
	CURLcode (*mime_data)(curl_mimepart *, const char *, size_t);
	CURLcode (*mime_filedata)(curl_mimepart *, const char *);
	CURLcode (*mime_type)(curl_mimepart *, const char *);
};

// nullptr without the library or one of its functions (logged once)
const Api *api()
{
	static Api a;
	static bool ok;
	static std::once_flag once;
	std::call_once(once, [] {
		void *lib = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
		if (lib == nullptr)
		{
			ERROR_LOG(NETWORK, "libcurl: %s: nothing can be downloaded", dlerror());
			return;
		}
		bool all = true;
		const auto get = [&](auto& fn, const char *name) {
			fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
			if (fn == nullptr)
			{
				ERROR_LOG(NETWORK, "libcurl: no %s: nothing can be downloaded", name);
				all = false;
			}
		};
		get(a.global_init, "curl_global_init");
		get(a.global_cleanup, "curl_global_cleanup");
		get(a.easy_init, "curl_easy_init");
		get(a.easy_setopt, "curl_easy_setopt");
		get(a.easy_perform, "curl_easy_perform");
		get(a.easy_cleanup, "curl_easy_cleanup");
		get(a.easy_getinfo, "curl_easy_getinfo");
		get(a.easy_strerror, "curl_easy_strerror");
		get(a.slist_append, "curl_slist_append");
		get(a.slist_free_all, "curl_slist_free_all");
		get(a.mime_init, "curl_mime_init");
		get(a.mime_free, "curl_mime_free");
		get(a.mime_addpart, "curl_mime_addpart");
		get(a.mime_name, "curl_mime_name");
		get(a.mime_data, "curl_mime_data");
		get(a.mime_filedata, "curl_mime_filedata");
		get(a.mime_type, "curl_mime_type");
		ok = all;
	});
	return ok ? &a : nullptr;
}

}

// Every option and info takes one argument, a long, a pointer or a curl_off_t: all 64 bits in one AArch64
// argument slot, passed on as they came. CURLoption and CURLINFO are int-sized enums, as libcurl's own va_start
// takes them.
#pragma clang diagnostic ignored "-Wvarargs"
extern "C" {

CURLcode curl_global_init(long flags)
{
	const Api *a = api();
	return a != nullptr ? a->global_init(flags) : CURLE_FAILED_INIT;
}

void curl_global_cleanup()
{
	if (const Api *a = api())
		a->global_cleanup();
}

CURL *curl_easy_init()
{
	const Api *a = api();
	return a != nullptr ? a->easy_init() : nullptr;
}

CURLcode curl_easy_setopt(CURL *curl, CURLoption option, ...)
{
	const Api *a = api();
	if (a == nullptr)
		return CURLE_FAILED_INIT;
	va_list args;
	va_start(args, option);
	void *value = va_arg(args, void *);
	va_end(args);
	return a->easy_setopt(curl, option, value);
}

CURLcode curl_easy_perform(CURL *curl)
{
	const Api *a = api();
	return a != nullptr ? a->easy_perform(curl) : CURLE_FAILED_INIT;
}

void curl_easy_cleanup(CURL *curl)
{
	if (const Api *a = api())
		a->easy_cleanup(curl);
}

CURLcode curl_easy_getinfo(CURL *curl, CURLINFO info, ...)
{
	const Api *a = api();
	if (a == nullptr)
		return CURLE_FAILED_INIT;
	va_list args;
	va_start(args, info);
	void *out = va_arg(args, void *);
	va_end(args);
	return a->easy_getinfo(curl, info, out);
}

const char *curl_easy_strerror(CURLcode code)
{
	const Api *a = api();
	return a != nullptr ? a->easy_strerror(code) : "libcurl.so.4 is missing";
}

curl_slist *curl_slist_append(curl_slist *list, const char *data)
{
	const Api *a = api();
	return a != nullptr ? a->slist_append(list, data) : nullptr;
}

void curl_slist_free_all(curl_slist *list)
{
	if (const Api *a = api())
		a->slist_free_all(list);
}

curl_mime *curl_mime_init(CURL *curl)
{
	const Api *a = api();
	return a != nullptr ? a->mime_init(curl) : nullptr;
}

void curl_mime_free(curl_mime *mime)
{
	if (const Api *a = api())
		a->mime_free(mime);
}

curl_mimepart *curl_mime_addpart(curl_mime *mime)
{
	const Api *a = api();
	return a != nullptr ? a->mime_addpart(mime) : nullptr;
}

CURLcode curl_mime_name(curl_mimepart *part, const char *name)
{
	const Api *a = api();
	return a != nullptr ? a->mime_name(part, name) : CURLE_FAILED_INIT;
}

CURLcode curl_mime_data(curl_mimepart *part, const char *data, size_t size)
{
	const Api *a = api();
	return a != nullptr ? a->mime_data(part, data, size) : CURLE_FAILED_INIT;
}

CURLcode curl_mime_filedata(curl_mimepart *part, const char *file)
{
	const Api *a = api();
	return a != nullptr ? a->mime_filedata(part, file) : CURLE_FAILED_INIT;
}

CURLcode curl_mime_type(curl_mimepart *part, const char *type)
{
	const Api *a = api();
	return a != nullptr ? a->mime_type(part, type) : CURLE_FAILED_INIT;
}

}
