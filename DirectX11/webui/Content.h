#pragma once

#include <map>
#include <string>
#include <vector>

namespace WebUI {
enum class Kind { Document, Style, Image, Font };

struct Asset {
	Kind kind;
	const wchar_t *mime;
	std::vector<unsigned char> data;
};

class Content {
	std::map<std::wstring, Asset> files;
public:
	bool load(const std::wstring &source, const std::wstring &entry);
	const Asset *find(const std::wstring &origin, const std::wstring &uri, Kind kind) const;
};
}
