// Where the NVIDIA runtime for DLSS is expected, and whether its files are there.
//
// The runtime (Streamline + the DLSS library) is licensed by NVIDIA and never ships with the
// addon: the developer fetches it after accepting NVIDIA's licences (the editor plugin's dialog or
// tools/fetch_nvidia_sdk.py; addons/latency_upscaling/nvidia_runtime.json names the files). This
// check only looks at file existence; it never loads anything.
#pragma once

#include <string>
#include <vector>

namespace lu::dlss {

struct RuntimeFiles {
	std::wstring dir;
	std::vector<std::string> missing; // file names (UTF-8) of the Super Resolution set not found in dir
	bool present() const { return missing.empty(); }
};

// The files DLSS Super Resolution needs (nvidia_runtime.json "super_resolution_files").
const std::vector<std::wstring> &super_resolution_files();

RuntimeFiles check_runtime_files(const std::wstring &dir);

// The files DLSS Frame Generation needs on top of those (nvidia_runtime.json "fg_files"): Streamline's
// Frame Generation, Reflex and PC-latency plugins and the Frame Generation library. (Defined here:
// tests/test_fetch_nvidia_sdk.py reads runtime_files.cpp and expects every DLL named there to be one
// of the Super Resolution set.)
inline const std::vector<std::wstring> &fg_files() {
	static const std::vector<std::wstring> files = {
		L"sl.dlss_g.dll",
		L"sl.reflex.dll",
		L"sl.pcl.dll",
		L"nvngx_dlssg.dll",
	};
	return files;
}

// The names (UTF-8) of `files` that are not regular files in `dir`. A missing folder lacks them all.
std::vector<std::string> missing_files(const std::wstring &dir, const std::vector<std::wstring> &files);

// "<folder of the addon's own DLL>\nvidia": addons/latency_upscaling/bin/nvidia in a project.
std::wstring default_runtime_dir();

std::string to_utf8(const std::wstring &text);

} // namespace lu::dlss
