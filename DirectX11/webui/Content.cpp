#include "Content.h"
#include "../IniSections.h"
#include <algorithm>
#include <filesystem>
#include <shlwapi.h>
#include <urlmon.h>
#include <wincodec.h>
#include <wrl/client.h>

#pragma comment(lib, "urlmon.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace WebUI {
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

static bool valid_image(Asset &asset)
{
	ComPtr<IWICImagingFactory> factory;
	ComPtr<IWICStream> stream;
	ComPtr<IWICBitmapDecoder> decoder;
	ComPtr<IWICBitmapFrameDecode> frame;
	GUID format;
	const GUID &expected = !wcscmp(asset.mime, L"image/png") ? GUID_ContainerFormatPng :
			!wcscmp(asset.mime, L"image/jpeg") ? GUID_ContainerFormatJpeg : GUID_ContainerFormatWebp;
	UINT w, h, count;
	return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
		SUCCEEDED(factory->CreateStream(&stream)) &&
		SUCCEEDED(stream->InitializeFromMemory(asset.data.data(), DWORD(asset.data.size()))) &&
		SUCCEEDED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) &&
		SUCCEEDED(decoder->GetContainerFormat(&format)) && format == expected &&
		SUCCEEDED(decoder->GetFrameCount(&count)) && count == 1 &&
		SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) &&
		w && h && w <= 8192 && h <= 8192 && uint64_t(w) * h <= 16777216;
}

static bool read_asset(const fs::path &path, Asset &asset, size_t &budget)
{
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
			FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	std::unique_ptr<void, decltype(&CloseHandle)> owner(file, CloseHandle);
	BY_HANDLE_FILE_INFORMATION info{};
	DWORD limit = (asset.kind == Kind::Document ? 1 : 8) << 20;
	if (!GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
			info.nNumberOfLinks != 1 || info.nFileSizeHigh || !info.nFileSizeLow ||
			info.nFileSizeLow > limit || info.nFileSizeLow > budget)
		return false;
	std::wstring final(32768, L'\0');
	auto n = GetFinalPathNameByHandleW(file, final.data(), DWORD(final.size()), FILE_NAME_NORMALIZED);
	if (!n || n >= final.size())
		return false;
	final.resize(n);
	if (final != L"\\\\?\\" + path.native())
		return false;
	DWORD read = 0;
	asset.data.resize(info.nFileSizeLow);
	if (!ReadFile(file, asset.data.data(), info.nFileSizeLow, &read, nullptr) || read != info.nFileSizeLow)
		return false;
	budget -= read;
	if (asset.kind == Kind::Image)
		return valid_image(asset);
	if (asset.kind == Kind::Document || asset.kind == Kind::Style)
		return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char *>(asset.data.data()), read, nullptr, 0) > 0;
	return true;
}

bool Content::load(const std::wstring &source, const std::wstring &entry)
{
	static const std::map<std::wstring, std::pair<Kind, const wchar_t *>> types = {
		{L".css", {Kind::Style, L"text/css; charset=utf-8"}},
		{L".png", {Kind::Image, L"image/png"}}, {L".jpg", {Kind::Image, L"image/jpeg"}},
		{L".jpeg", {Kind::Image, L"image/jpeg"}}, {L".webp", {Kind::Image, L"image/webp"}},
		{L".woff2", {Kind::Font, L"font/woff2"}},
	};
	try {
		auto folder = fs::path(source).parent_path();
		if (folder.has_root_path() || std::ranges::find(folder, fs::path(L"..")) != folder.end())
			return false;
		// The launcher can junction the mod library to another drive. Anchor assets at the physical INI directory.
		auto owner = fs::canonical(fs::path(migoto_directory()) / folder);
		if (PathIsUNCW(owner.c_str()) || GetDriveTypeW(owner.root_path().c_str()) == DRIVE_REMOTE)
			return false;
		auto main = (owner / entry).lexically_normal();
		auto root = main.parent_path();
		for (auto p = root; p != owner; p = p.parent_path())
			if (!p.has_relative_path() || (GetFileAttributesW(p.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
				return false;
		size_t budget = 32 << 20;
		auto &document = files[L"/index.html"];
		document = {Kind::Document, L"text/html; charset=utf-8"};
		if (!read_asset(main, document, budget))
			return false;
		size_t count = 0;
		for (auto &item : fs::recursive_directory_iterator(root)) {
			if (++count > 1024 || (GetFileAttributesW(item.path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT))
				return false;
			if (!item.is_regular_file())
				continue;
			auto ext = item.path().extension().native();
			std::ranges::transform(ext, ext.begin(), ::towlower);
			auto type = types.find(ext);
			if (type == types.end())
				continue;
			auto &asset = files[L"/" + item.path().lexically_relative(root).generic_wstring()];
			asset = {type->second.first, type->second.second};
			if (!read_asset(item.path(), asset, budget))
				return false;
		}
		return true;
	} catch (const fs::filesystem_error &) {
		return false;
	}
}

const Asset *Content::find(const std::wstring &origin, const std::wstring &uri, Kind kind) const
{
	if (!uri.starts_with(origin) || uri.size() > 4096)
		return nullptr;
	ComPtr<IUri> parsed;
	if (FAILED(CreateUri(uri.c_str(), Uri_CREATE_CANONICALIZE, 0, &parsed)))
		return nullptr;
	BSTR raw = nullptr;
	if (parsed->GetPath(&raw) != S_OK)
		return nullptr;
	std::wstring path(raw, SysStringLen(raw));
	SysFreeString(raw);
	DWORD length = DWORD(path.size() + 1);
	std::wstring decoded(length, L'\0');
	if (FAILED(UrlUnescapeW(path.data(), decoded.data(), &length, URL_UNESCAPE_AS_UTF8)))
		return nullptr;
	decoded.resize(length);
	auto it = files.find(decoded);
	return it != files.end() && it->second.kind == kind ? &it->second : nullptr;
}
}
