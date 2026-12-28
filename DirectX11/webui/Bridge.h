#pragma once

#include "Runtime.h"

namespace WebUI {
struct Bridge {
	std::wstring token;
	bool ready = false;
	std::wstring init(const Document &document) const;
	std::wstring encode(const Update &update) const;
	bool receive(Document &doc, std::wstring_view message);
};
}
