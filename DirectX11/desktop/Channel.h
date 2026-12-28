#pragma once

// The channel to Nahida Desktop (docs/desktop-channel.md): a named pipe the
// DLL serves from a thread of its own once the game presents, with
// [Desktop] channel = 1. The render thread never waits for the pipe or for
// that thread: what it sends goes through queues of bounded size, and what the
// client asks for that touches 3DMigoto's state is carried out at the next
// Present, in DesktopChannelFrame().

#include <stdint.h>
#include <memory>
#include <string>
#include <vector>
#include "Protocol.h"

class HackerDevice;
class HackerContext;
class HackerSwapChain;
class KeyOverrideBase;
struct DesktopKeySource;
class CommandListVariable;
enum class KeyOverrideType;

// [Desktop] channel, as read by the first configuration load. Every hook of
// the channel checks this first.
extern bool desktop_channel_enabled;

// The [Desktop] section, from LoadConfigFile()
void ParseDesktopSection();

// At every Present, from the presenting thread. hacker_context is the
// device's immediate context, NULL on D3D12 and Vulkan. D3D11 uses swap_chain
// until that chain is released or another one presented many times without
// it; other swap chains do not advance the channel.
bool DesktopChannelInput(HackerDevice *device);
void DesktopChannelFrame(HackerDevice *device, HackerContext *hacker_context, uint8_t render_api,
	HackerSwapChain *swap_chain = NULL);
void DesktopChannelSwapChainReleased(HackerSwapChain *swap_chain);
// After the configuration was reloaded
void DesktopChannelReloaded();
// When a toggle lock blocked an eligible in-game key binding press
void DesktopChannelToggleLockBlocked();
// From DllMain; sends SHUTDOWN when the process is terminating
void DesktopChannelDetach(bool process_terminating);

// Config load lifecycle, diagnostics, active mods/conflicts, and key bindings
void DesktopChannelBeginConfigLoad();
float DesktopValueBeforeTrial(CommandListVariable *var);
bool DesktopTrialOwns(CommandListVariable *var);
float DesktopPersistentValue(CommandListVariable *var);
void DesktopChannelEndConfigLoad(uint32_t loaded_inis);
void DesktopChannelSetParseFile(const wchar_t *ini_path);
void DesktopChannelSetParseLine(uint32_t line);
void DesktopChannelSetParseSection(const wchar_t *section);
bool DesktopChannelCapturingDiagnostics();
void DesktopChannelNoteDiagnostic(int log_level, const wchar_t *message);
uint32_t DesktopChannelRegisterIniPath(const std::wstring &ini_path);
void DesktopChannelRecordIniHit(uint32_t ini_id);
void DesktopChannelRecordConflict(uint8_t kind, uint64_t hash, const uint32_t *ini_ids, size_t count);
void DesktopChannelRegisterKeyBinding(const std::wstring &section, const std::wstring &ini_path,
	KeyOverrideType type, const std::vector<std::wstring> &keys, const std::vector<std::wstring> &back_keys,
	const std::shared_ptr<std::vector<std::wstring>> &toggle_lock_directories,
	const std::shared_ptr<KeyOverrideBase> &listener);
void DesktopChannelNoteKeyTransition(CommandListVariable *var, const std::shared_ptr<const DesktopKeySource> &key);

bool DesktopChannelConnected();
bool DesktopToggleLocked(const std::vector<std::wstring> &directories);
uint32_t DesktopChannelConnection();
enum class DesktopSend { REPLY, EVENT, INPUT };
// Queues a frame for the client. Only from code that DesktopChannelFrame(),
// DesktopChannelSwapChainReleased() or DesktopChannelReloaded() runs, which
// hold the lock that guards the queue. INPUT frames are never dropped for
// the limit on events.
void DesktopChannelQueue(DesktopSend kind, std::vector<uint8_t> &&frame, uint32_t connection);
void DesktopChannelEncodeFailed(DesktopProtocol::MessageType type);
template <class M> void DesktopChannelQueueMessage(DesktopSend kind, DesktopProtocol::MessageType type,
	uint32_t request_id, M &message, uint32_t connection)
{
	std::vector<uint8_t> frame;
	if (DesktopProtocol::EncodeFrame(type, request_id, message, &frame))
		DesktopChannelQueue(kind, std::move(frame), connection);
	else
		DesktopChannelEncodeFailed(type);
}
void DesktopChannelQueueError(uint32_t request_id, const char *code, const std::string &detail, uint32_t connection);
// Under the same rule: hands what was queued to the pipe thread, waiting for
// the queue lock, then lets DesktopChannelSendInput() queue input of
// connection only, 0 for none. Input that the window's thread was handling
// when a capture ended is dropped rather than sent after the end.
void DesktopChannelSetInputConnection(uint32_t connection);
// Queues an OverlayInput frame from any thread, behind what is queued already.
// Capture ended from here also closes the input to the connection.
// Waits only for the pipe thread to move the queue. When the client falls
// behind, moves are dropped before other input, and releases and the end of a
// capture are kept. False when a release was dropped all the same: the queue
// holds nothing but releases, and the capture has to end.
bool DesktopChannelSendInput(DesktopProtocol::OverlayInput &input, uint32_t connection);

std::string DesktopUtf8(const wchar_t *text, size_t length = (size_t)-1);
