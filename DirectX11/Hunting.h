// Hunting
//  This code is to implement the Hunting mechanism as a separate compilation from the main wrapper code.
//  It implements all the shader management based on user input via key presses from Input.

#include "HackerDevice.h"
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

struct ShaderIncludeRead {
	static std::wstring resolve_path(const std::wstring &path);
	explicit ShaderIncludeRead(const std::wstring &resolved_path);

	bool opened;
	UINT size = 0;
	std::unique_ptr<char[]> data;
};

class ShaderIncludeReads {
	std::mutex mutex;
	std::unordered_map<std::wstring, ShaderIncludeRead> files;
public:
	// Entries are immutable until the loading thread joins all compilers.
	const ShaderIncludeRead &get(const std::wstring &path)
	{
		std::lock_guard lock(mutex);
		return files.try_emplace(path, path).first->second;
	}
	size_t size() const { return files.size(); }
	void clear() { files.clear(); }
};

struct ShaderIncludeFile {
	std::wstring path;
	// No contents means Open tried this path before falling back to the working directory.
	std::optional<std::string> contents;
};

// Custom #include handler used to track which shaders need to be reloaded after an included file is modified
class MigotoIncludeHandler : public ID3DInclude
{
	std::vector<std::string> dir_stack;
	std::vector<ShaderIncludeFile> *files;
	ShaderIncludeReads *reads;

	void push_dir(const char *path);
public:
	MigotoIncludeHandler(const char *path, std::vector<ShaderIncludeFile> *files = nullptr, ShaderIncludeReads *reads = nullptr);

	STDMETHOD(Open)(D3D_INCLUDE_TYPE IncludeType, LPCSTR pFileName, LPCVOID pParentData, LPCVOID *ppData, UINT *pBytes);
	STDMETHOD(Close)(LPCVOID pData);
};

void TimeoutHuntingBuffers();
void ParseHuntingSection();
void DumpUsage(wchar_t *dir);

void RegisterVisitedIndexBufferNoLock(uint32_t hash);
void RegisterVisitedIndexBuffer(uint32_t hash);
void RegisterVisitedVertexBufferNoLock(uint32_t hash, uint32_t slot_id);
void RegisterVisitedVertexBuffer(uint32_t hash, uint32_t slot_id);
void PurgeStaleVisitedBufferHashes(HackerDevice* device);
// Once a frame while hunting, before the keys are looked at
void UpdateHuntingBufferSelection(HackerDevice* device);
