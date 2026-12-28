#pragma once

#include "Runtime.h"

namespace WebUI {
struct Pointer {
	UINT message, keys;
	int delta;
	POINT client;
	bool movable;
};

bool Attach(const std::shared_ptr<Document> &document);
void Detach(const Document &document);
void SetBounds(const Document &document, RECT rect);
void TakePointers(const Document &document, std::vector<Pointer> &events);
bool OwnsLeftButton();
}
