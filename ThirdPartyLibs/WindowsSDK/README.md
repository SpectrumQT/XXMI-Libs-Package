# Retained Windows SDK header

This directory is **not** a copy of the Windows SDK. It contains one
Microsoft-authored header:

- `um/d3d11TokenizedProgramFormat.hpp` — the Direct3D 11 tokenized-program
  format declarations, including the enums, constants, and decoding helpers
  used to interpret DXBC shader tokens.

The header carries Microsoft's copyright notice and its own description,
"D3D11 Tokenized Program Format". This copy corresponds to the header shipped
with Windows 10 SDK 10.0.10240.0 (the contents were compared with that SDK
copy; line-ending differences may be present).

## Why this file is here

`DirectX11/ByteCodeReader.cpp` includes
`um/d3d11TokenizedProgramFormat.hpp` and uses its D3D10/D3D11 shader-token
definitions to inspect DXBC bytecode and extract shader resource bindings.

This legacy header is not consistently available in newer Windows SDK
installations, including the SDK environment used by CI. Keeping this single
header in the repository makes the bytecode reader build reproducibly without
requiring developers or CI workers to install an older SDK.

All other Windows platform headers and libraries continue to come from the
selected, installed Windows SDK. Do not treat this folder as a replacement
Windows SDK; it is a narrowly scoped compatibility copy for the DXBC reader.
