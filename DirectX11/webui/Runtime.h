#pragma once

#include "Config.h"
#include <array>
#include <atomic>
#include <memory>
#include <windows.h>

class HackerDevice;
struct PresentWindow;

namespace WebUI {
struct Control {
	std::wstring alias;
	Domain domain;
};

struct Value {
	float number = 0;
	uint32_t revision = 0;
	bool valid = false;
	bool writable = false;
};

enum class Operation { Commit, Invoke, Sync };
struct Request {
	Operation operation;
	uint32_t sequence, id, revision;
	int selection;
};

enum class Status { Patch, Applied, Unchanged, Conflict, Locked, Invalid, Resync };
struct Update {
	Status status = Status::Patch;
	uint32_t sequence = 0;
	std::vector<std::pair<uint32_t, Value>> values;
};

// Each direction has one producer and one consumer for the lifetime of a document.
template<class T, size_t Capacity> class Queue {
	std::array<T, Capacity> entries;
	std::atomic<size_t> read = 0, written = 0;
public:
	bool push(T value)
	{
		auto next = written.load(std::memory_order_relaxed);
		if (next - read.load(std::memory_order_acquire) == Capacity)
			return false;
		entries[next % Capacity] = std::move(value);
		written.store(next + 1, std::memory_order_release);
		return true;
	}

	bool pop(T &value)
	{
		auto next = read.load(std::memory_order_relaxed);
		if (next == written.load(std::memory_order_acquire))
			return false;
		value = std::move(entries[next % Capacity]);
		read.store(next + 1, std::memory_order_release);
		return true;
	}
};

struct Document {
	uint64_t generation;
	uintptr_t presenter;
	unsigned idle_seconds;
	HWND window;
	std::wstring source, entry;
	Anchor anchor;
	std::shared_ptr<Placement> placement;
	int width, height, x, y;
	std::vector<Control> controls;
	std::vector<std::wstring> actions;
	std::vector<Value> initial;

	std::atomic<bool> revoked = false;
	std::atomic<bool> ready = false;
	std::atomic<bool> suspended = false;
	std::atomic<HRESULT> failure = S_OK;
	std::atomic<DWORD> thread = 0;
	std::atomic<DWORD> browser = 0;
	Queue<Request, 64> requests;
	Queue<Update, 128> updates;
};

std::shared_ptr<Document> Current();
void Reset();
bool Frame(HackerDevice *device, const PresentWindow &window, bool disabled = false);
}
