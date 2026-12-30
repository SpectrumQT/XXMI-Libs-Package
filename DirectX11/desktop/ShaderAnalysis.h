#pragma once
#include "Protocol.h"

namespace DesktopShaders {

using Reply = void (*)(uint32_t connection, std::vector<uint8_t> frame);
bool Submit(uint32_t connection, const DesktopProtocol::FrameHeader &header, const uint8_t *payload, Reply send);
void CancelRequest(uint32_t target);
void Disconnect();

}
