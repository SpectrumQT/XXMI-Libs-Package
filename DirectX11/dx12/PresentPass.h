#pragma once

#include <d3d11_1.h>
#include <cstdint>

class Dx12SwapChain;
struct ShimResource;

// What HackerSwapChain does around Present for D3D11: the engine's per frame
// work, with the [Present] command list before the frame is presented and the
// post one after. The commands those record are executed on the swap chain's
// queue right away, so they land on the finished frame and at the start of
// the next one like they do on D3D11. With the end of the game's frame known
// apart from the presents (FrameBoundary.h), both run at that end for what
// they do to variables and the like, and both before each picture is
// presented for the rest (FrameDriver.cpp).
uint64_t Dx12PresentBegin(Dx12SwapChain *swap_chain);
void Dx12PresentEnd(Dx12SwapChain *swap_chain, uint64_t serial, HRESULT result);

HRESULT Dx12SwapChainBuffersIdle(Dx12SwapChain *swap_chain);
// With the shim lock held on either side of the native resize.
void Dx12SwapChainBuffersSuspended(Dx12SwapChain *swap_chain);
void Dx12SwapChainBuffersResized(Dx12SwapChain *swap_chain, HRESULT hr);
void Dx12SwapChainBuffersReleased(Dx12SwapChain *swap_chain);

// Draws the hunting overlay and the notices to the buffer that will be
// presented next. Needs the shim's lock, which the command lists run under.
// False if it was not drawn, as from the command list of a draw of the game.
bool Dx12DrawOverlay();

// What "bb" is in a command list: the buffer that will be presented next,
// with a reference. NULL if nothing is being presented through us.
ID3D11Resource* Dx12ShimBackBuffer();

// Whether a list of ours may use this swap chain buffer: only the one being
// presented, while the command lists of the present run outside the boundary
// pass. Only then is its state known, and put back before it is presented.
// The others may be queued for presentation. With the shim lock held.
bool Dx12ShimPresentBufferUsable(const ShimResource *resource);
