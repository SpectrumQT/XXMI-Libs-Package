#pragma once

#include <d3d12.h>

// What DRED (see enable_dred in Dx12Hooks.cpp) kept of a removed device,
// through note: the command lists the GPU had not got through, and what was at
// the address of a page fault, of the mods and of the game
void Dx12NoteDred(ID3D12Device *device, void (*note)(const char *format, ...));

void Dx12CheckDeviceRemoval(ID3D12Device *device);

// The Desktop channel monitors D3D12 removal even without DRED or stall
// dumps. Vulkan reports device loss separately. A config reload can enable
// the watcher after shim creation.
void Dx12WatchDevice(ID3D12Device *device);
