// The NVIDIA runtime's file lists and the existence check behind "the runtime is not installed" /
// "the Frame Generation runtime files are missing" (dlss/runtime_files.h). The lists are those of
// addons/latency_upscaling/nvidia_runtime.json ("super_resolution_files", "fg_files").
#include "dlss/runtime_files.h"
#include "test_framework.h"

#include <windows.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace lu::dlss;

namespace {

std::wstring make_temp_dir() {
	wchar_t base[MAX_PATH] = {};
	GetTempPathW(MAX_PATH, base);
	const std::wstring dir = std::wstring(base) + L"lu_runtime_files_test_" + std::to_wstring(GetCurrentProcessId());
	CreateDirectoryW(dir.c_str(), nullptr);
	return dir;
}

void touch(const std::wstring &dir, const std::wstring &name) {
	const HANDLE file = CreateFileW((dir + L"\\" + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file != INVALID_HANDLE_VALUE) {
		CloseHandle(file);
	}
}

void remove_all(const std::wstring &dir, const std::vector<std::wstring> &names) {
	for (const std::wstring &name : names) {
		DeleteFileW((dir + L"\\" + name).c_str());
		RemoveDirectoryW((dir + L"\\" + name).c_str());
	}
	RemoveDirectoryW(dir.c_str());
}

bool contains(const std::vector<std::string> &list, const char *name) {
	return std::find(list.begin(), list.end(), name) != list.end();
}

} // namespace

TEST(runtime_files_lists_match_the_runtime_manifest) {
	const std::vector<std::wstring> sr = { L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss.dll", L"nvngx_dlss.dll" };
	const std::vector<std::wstring> fg = { L"sl.dlss_g.dll", L"sl.reflex.dll", L"sl.pcl.dll", L"nvngx_dlssg.dll" };
	CHECK(super_resolution_files() == sr);
	CHECK(fg_files() == fg);
}

TEST(runtime_files_reports_what_a_folder_lacks) {
	// A folder that does not exist lacks every file.
	const std::wstring nowhere = make_temp_dir() + L"_missing";
	CHECK_EQ(missing_files(nowhere, fg_files()).size(), fg_files().size());
	CHECK(!check_runtime_files(nowhere).present());
	CHECK_EQ(check_runtime_files(nowhere).missing.size(), super_resolution_files().size());

	// Super Resolution installed, Frame Generation only partly (an older runtime, a pruned export).
	const std::wstring dir = make_temp_dir();
	for (const std::wstring &name : super_resolution_files()) {
		touch(dir, name);
	}
	touch(dir, L"sl.reflex.dll");
	touch(dir, L"sl.pcl.dll");
	CreateDirectoryW((dir + L"\\nvngx_dlssg.dll").c_str(), nullptr); // a folder of that name is not the file
	CHECK(check_runtime_files(dir).present());
	CHECK(check_runtime_files(dir + L"\\").present()); // with or without a trailing separator
	const std::vector<std::string> missing = missing_files(dir, fg_files());
	CHECK_EQ(missing.size(), size_t(2));
	CHECK(contains(missing, "sl.dlss_g.dll"));
	CHECK(contains(missing, "nvngx_dlssg.dll"));
	CHECK(!contains(missing, "sl.reflex.dll"));

	// Complete.
	RemoveDirectoryW((dir + L"\\nvngx_dlssg.dll").c_str());
	touch(dir, L"nvngx_dlssg.dll");
	touch(dir, L"sl.dlss_g.dll");
	CHECK(missing_files(dir, fg_files()).empty());

	std::vector<std::wstring> all = super_resolution_files();
	all.insert(all.end(), fg_files().begin(), fg_files().end());
	remove_all(dir, all);
}
