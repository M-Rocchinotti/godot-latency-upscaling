#include "hook/iat_patch.h"
#include "test_framework.h"

#include <cstring>

using namespace lu::hook;

namespace {

DWORD WINAPI fake_process_id() {
	return 4242;
}

// Calls the import through this executable's IAT. noinline: the call must really go through
// the import slot each time instead of being folded by the optimizer.
__declspec(noinline) DWORD call_process_id() {
	return GetCurrentProcessId();
}

void *real_process_id() {
	return reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetCurrentProcessId"));
}

} // namespace

TEST(iat_patch_redirects_and_restores_an_import) {
	const DWORD real_pid = call_process_id();
	std::string error;
	const std::vector<IatSlot> slots = patch_imports(GetModuleHandleW(nullptr), "GetCurrentProcessId", real_process_id(),
			reinterpret_cast<void *>(&fake_process_id), &error);
	CHECK(error.empty());
	CHECK(!slots.empty());
	CHECK_EQ(call_process_id(), static_cast<DWORD>(4242));
	for (const IatSlot &slot : slots) {
		CHECK(_stricmp(slot.dll.c_str(), "KERNEL32.dll") == 0 || slot.dll.find("api-ms-win") == 0);
		CHECK(slot.original != nullptr);
	}
	restore_imports(slots);
	CHECK_EQ(call_process_id(), real_pid);
}

TEST(iat_patch_ignores_functions_that_are_not_imported) {
	std::string error;
	const std::vector<IatSlot> slots = patch_imports(GetModuleHandleW(nullptr), "NoSuchFunctionAnywhere", nullptr,
			reinterpret_cast<void *>(&fake_process_id), &error);
	CHECK(slots.empty());
	CHECK(error.empty());
}

TEST(iat_patch_rejects_a_non_pe_module) {
	alignas(16) static unsigned char not_an_image[4096] = {};
	std::string error;
	const std::vector<IatSlot> slots = patch_imports(reinterpret_cast<HMODULE>(not_an_image), "LoadLibraryA", nullptr,
			reinterpret_cast<void *>(&fake_process_id), &error);
	CHECK(slots.empty());
	CHECK(!error.empty());
}

TEST(iat_patch_rejects_null_arguments) {
	std::string error;
	CHECK(patch_imports(nullptr, "LoadLibraryA", nullptr, reinterpret_cast<void *>(&fake_process_id), &error).empty());
	CHECK(!error.empty());
}

TEST(select_chain_target_uses_the_common_original) {
	int a = 0, b = 0;
	std::vector<IatSlot> slots(3);
	slots[0].original = &a;
	slots[1].original = &a;
	slots[2].original = &a;
	bool mismatch = true;
	CHECK_EQ(select_chain_target(slots, &b, &mismatch), static_cast<void *>(&a));
	CHECK(!mismatch);
}

TEST(select_chain_target_falls_back_to_real_on_mismatch) {
	int a = 0, b = 0, real = 0;
	std::vector<IatSlot> slots(2);
	slots[0].original = &a;
	slots[1].original = &b;
	bool mismatch = false;
	CHECK_EQ(select_chain_target(slots, &real, &mismatch), static_cast<void *>(&real));
	CHECK(mismatch);
}

TEST(select_chain_target_ignores_null_originals) {
	int a = 0, real = 0;
	std::vector<IatSlot> slots(3);
	slots[0].original = nullptr;
	slots[1].original = &a;
	slots[2].original = nullptr;
	bool mismatch = true;
	CHECK_EQ(select_chain_target(slots, &real, &mismatch), static_cast<void *>(&a));
	CHECK(!mismatch);
}

TEST(select_chain_target_defaults_to_real_when_all_null) {
	int real = 0;
	std::vector<IatSlot> slots(2); // both originals null
	bool mismatch = true;
	CHECK_EQ(select_chain_target(slots, &real, &mismatch), static_cast<void *>(&real));
	CHECK(!mismatch);
}

TEST(install_failure_reason_names_the_patch_error_when_there_was_one) {
	// No import at all: the build is unsupported.
	const std::string no_import = install_failure_reason("");
	CHECK(no_import.find("does not import LoadLibraryA/W") != std::string::npos);
	CHECK(no_import.find("unsupported build") != std::string::npos);
	// The import exists but could not be patched: that is the reason, not "unsupported build".
	const std::string failed = install_failure_reason("LoadLibraryA: VirtualProtect failed (error 5)");
	CHECK(failed == "could not patch the host's import table: LoadLibraryA: VirtualProtect failed (error 5)");
	CHECK(failed.find("unsupported build") == std::string::npos);
	// What patch_imports really reports for a broken module ends up in the reason the same way.
	char not_a_module[4096] = {};
	std::string error;
	int replacement = 0;
	CHECK(patch_imports(reinterpret_cast<HMODULE>(not_a_module), "LoadLibraryA", nullptr, &replacement, &error).empty());
	CHECK(!error.empty());
	CHECK(install_failure_reason(error).find(error) != std::string::npos);
}
