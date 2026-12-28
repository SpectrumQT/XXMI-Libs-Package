#pragma once

#include "Passes.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace DesktopAnalysis {
constexpr uint32_t command_option = 1u << 26;

class CommandBatch {
	struct Draw {
		uint32_t frame, number;
		bool mod;
	};
	struct Event {
		uint32_t definition, parent, depth;
		bool post;
		const char *result = nullptr;
		std::string slot;
		float value = 0;
		bool assigned = false;
	};
	struct Execution {
		uint32_t id, start, end;
		const char *outcome = "unknown";
		std::vector<Draw> draws;
	};
	using Definitions = std::map<std::pair<std::wstring, std::wstring>, uint32_t>;
	Definitions definitions;
	std::vector<Definitions::iterator> pending;
	std::vector<Event> events;
	std::vector<Execution> executions;
	uint32_t next = 0, cursor = 0, depth = 0;
	size_t remaining = 16 << 20;
	size_t checkpoint = 0;
	bool reserve(size_t bytes);
	void begin();
	void end();
	friend class CommandScope;
public:
	// A folded operation can enter several nested conditions before its selected command.
	class Item {
		CommandBatch *batch;
		uint32_t cursor, depth;
	public:
		Item(CommandBatch *batch, const std::wstring &line, bool post, const std::wstring *section = nullptr) : batch(batch) {
			if (batch) {
				cursor = batch->cursor;
				depth = batch->depth;
				batch->Enter(line, post, section);
			}
		}
		~Item() {
			if (batch) {
				batch->cursor = cursor;
				batch->depth = depth;
			}
		}
		Item(const Item &) = delete;
		Item &operator=(const Item &) = delete;
	};
	void Link(uint32_t frame, uint32_t draw, bool mod);
	void Enter(const std::wstring &line, bool post, const std::wstring *section = nullptr);
	void Result(const char *result);
	void Assign(float value);
	void Bind(std::string slot, const char *result);
	void Outcome(const char *outcome);
	bool Write(const std::wstring &path) const;
};

extern thread_local CommandBatch *commands;
CommandBatch *RecordingCommands();

class CommandScope {
	bool owner = false;
	CommandBatch *batch = nullptr;
public:
	explicit CommandScope(bool enabled) {
		if (enabled && !pass_execution) {
			if (auto *passes = Passes()) {
				pass_execution = passes->Begin();
				owner = true;
			}
		}
		if (enabled && !commands && (batch = RecordingCommands())) {
			batch->begin();
			commands = batch;
		}
	}
	void Finish() {
		if (owner) {
			pass_execution = 0;
			owner = false;
		}
		if (batch) {
			commands = nullptr;
			batch->end();
			batch = nullptr;
		}
	}
	~CommandScope() { Finish(); }
	CommandScope(const CommandScope &) = delete;
	CommandScope &operator=(const CommandScope &) = delete;
};
}
