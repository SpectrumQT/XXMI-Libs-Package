#pragma once

#include <windows.h>
#include <memory>

namespace WebUI {
struct Document;
bool CanDisplay(HWND window);
void Shutdown();
void Start(const std::shared_ptr<Document> &document);
}
