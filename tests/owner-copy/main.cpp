/*
 *  Owner copy test (docs/FORK_DIVERGENCE.md#one-copy-per-process). Windows: TLS slots (TlsAlloc);
 *  Linux: pthread keys (PTHREAD_KEYS_MAX) — the same per-copy resource of OpenSSL/librdkafka.
 *  A non-isolated 1C connection loads a NEW copy of the dll for every session and never unloads it.
 *  The test does the same: N copies under different file names in one process, kept loaded; each
 *  creates an object, sets security.protocol=ssl and starts a producer (librdkafka + OpenSSL).
 *  Checks: every object is made by the code of the FIRST copy, and the process keeps free TLS slots.
 *  No broker is needed (the producer only starts, nothing is sent).
 *
 *  Usage: owner_copy <path to SimpleKafka1C.dll> [copies=300]
 */

#include "addin_host.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#endif

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace
{
	int g_checks = 0;
	int g_failures = 0;

	void check(bool ok, const std::string& what)
	{
		++g_checks;
		if (!ok) ++g_failures;
		std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
	}

	// Module that holds the code of a component object (its vtable)
	const void* moduleOf(const void* object)
	{
		const void* vtable = *static_cast<void* const*>(object);
#ifdef _WIN32
		HMODULE h = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			static_cast<LPCWSTR>(vtable), &h);
		return h;
#else
		Dl_info info{};
		return dladdr(vtable, &info) ? info.dli_fbase : nullptr;
#endif
	}

	int freeTlsSlots()
	{
#ifdef _WIN32
		std::vector<DWORD> taken;
		for (DWORD i; (i = TlsAlloc()) != TLS_OUT_OF_INDEXES;) taken.push_back(i);
		for (DWORD i : taken) TlsFree(i);
#else
		std::vector<pthread_key_t> taken;
		for (pthread_key_t k; pthread_key_create(&k, nullptr) == 0;) taken.push_back(k);
		for (pthread_key_t k : taken) pthread_key_delete(k);
#endif
		return static_cast<int>(taken.size());
	}

	unsigned long processId()
	{
#ifdef _WIN32
		return GetCurrentProcessId();
#else
		return static_cast<unsigned long>(getpid());
#endif
	}
}

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		std::printf("usage: owner_copy <SimpleKafka1C.dll> [copies]\n");
		return 2;
	}
	const int copies = argc > 2 ? std::atoi(argv[2]) : 300;
	const auto dir = std::filesystem::temp_directory_path() / ("sk_owner_" + std::to_string(processId()));
	std::filesystem::create_directories(dir);
	const int tlsBefore = freeTlsSlots();

	std::vector<std::unique_ptr<Library>> libs;  // never unloaded, as in rphost
	std::vector<std::unique_ptr<AddIn>> objects;
	const void* first = nullptr;
	int foreign = 0, notStarted = 0;
	for (int i = 0; i < copies; ++i)
	{
		const auto path = dir / ("SimpleKafka1C_" + std::to_string(i) + std::filesystem::path(argv[1]).extension().string());
		std::filesystem::copy_file(argv[1], path, std::filesystem::copy_options::overwrite_existing);
		libs.push_back(std::make_unique<Library>(path.string()));
		auto addin = std::make_unique<AddIn>(*libs.back());
		addin->call("УстановитьПараметр", {std::string("security.protocol"), std::string("ssl")});
		if (!addin->callBool("ИнициализироватьПродюсера", {std::string("127.0.0.1:1")})) ++notStarted;
		// a raw object of this copy, only to see whose code made it
		static const std::u16string cls = u"simpleKafka1C";
		IComponentBase* raw = nullptr;
		libs.back()->getClassObject(reinterpret_cast<const WCHAR_T*>(cls.c_str()), &raw);
		const void* m = raw ? moduleOf(raw) : nullptr;
		if (raw) libs.back()->destroyObject(&raw);
		if (i == 0) first = m;
		else if (m != first) ++foreign;
		objects.push_back(std::move(addin));
	}
	const int tlsAfter = freeTlsSlots();
	std::printf("copies %d, free TLS slots before %d, after %d\n", copies, tlsBefore, tlsAfter);
	check(first != nullptr, "first copy made its object");
	check(foreign == 0, "every object made by the first copy (" + std::to_string(foreign) + " made elsewhere)");
	check(notStarted == 0, "producer started in every object (" + std::to_string(notStarted) + " failed)");
	check(tlsBefore - tlsAfter < 64, "TLS slots / pthread keys not taken per copy (" + std::to_string(tlsBefore - tlsAfter) + " used)");

	objects.clear();  // DestroyObject through later copies must reach the owner's heap without a crash
	check(true, "all objects destroyed");
	std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
