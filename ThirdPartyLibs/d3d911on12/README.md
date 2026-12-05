# D3D11-on-12 / D3D9-on-12 headers

This directory contains Microsoft-authored Direct3D headers used by the
Windows build:

- `include/d3d11on12.h` declares the Direct3D 11-on-12 COM interfaces. It is
  a Microsoft-generated header (the file identifies MIDL compiler version
  8.01.0628 and carries Microsoft's copyright notice).
- `include/d3d9on12.h` is the companion Microsoft Direct3D 9-on-12 header.
- `LICENSE.txt` contains the MIT license notice distributed with this copy.

## Why these files are here

The project builds ReShade's D3D11-on-12 integration. In particular,
`ThirdPartyLibs/ReShade/source/d3d11/d3d11on12_device.hpp` implements
`ID3D11On12Device2` and includes `d3d11on12.h`. The header is therefore a
compile-time dependency of the D3D11-on-12 hooking layer.

The headers are kept in the repository so the project has a known declaration
set for this dependency instead of relying on the exact contents of whichever
Windows SDK is installed on a build machine. The project still uses the
installed Windows SDK for the rest of the Windows platform headers and
libraries.

These are header files, not an implementation of D3D11-on-12 and not a
redistributable runtime. Availability of the corresponding interfaces at
runtime is determined by the Windows version and graphics stack.

The current code path directly uses `d3d11on12.h`; `d3d9on12.h` is retained
as the companion header from the same Microsoft header set.
