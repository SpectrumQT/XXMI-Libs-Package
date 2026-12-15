# Runtime dependencies

`d3d11.dll` loads some libraries from its own folder when a feature first needs them. `Dependencies/runtime-dependencies.json` lists them, and every release uploads it as the asset `runtime-dependencies.json` together with each library it names. A launcher that installs `d3d11.dll` from a release reads it to know what else to install, so a new library needs no change to the launcher.

```json
{
  "schema": 1,
  "files": [
    { "name": "SPIRV-Tools-shared.dll", "for": ["vulkan"], "purpose": "..." }
  ]
}
```

* `schema`: 1.
* `files`: the libraries, at most 16.
  * `name`: the file name, which is also the name of its release asset: letters, digits, `.`, `_` and `-`, ending in `.dll`, with no path. `d3d11.dll`, `3dmloader.dll` and `d3dcompiler_47.dll` cannot be listed.
  * `for`: the rendering APIs that use it, of `dx11`, `dx12` and `vulkan`. Only for people to read.
  * `purpose`: what it does. Only for people to read.

What the libraries do now:

| Library | Used for |
| --- | --- |
| `dxcompiler.dll` | Shaders of mods on D3D12 games whose own shaders are DXIL, and on Vulkan games with `vk_backend = native` (DXC 1.9 or later) |
| `dxil.dll` | Signing the DXIL that `dxcompiler.dll` compiles for D3D12 games |
| `SPIRV-Tools-shared.dll` | [SPIR-V ShaderRegex](ini-language-extensions/spirv-shader-regex/README.md) on Vulkan games |

Without one of them only its feature is missing, and the log says so.

## For a launcher

* Install every listed file next to `d3d11.dll` in every folder that `d3d11.dll` is installed in, whatever `for` says. The rendering API of a game is not known before it runs, and a library is only loaded when it is needed.
* Take each file only from the asset of that name in the same release, checked against the digest GitHub publishes for the asset, and at most 64 MiB. Leave out a release whose manifest names a file that it does not have as an asset.
* Refuse a manifest that breaks the rules above, or is over 64 KiB. Ignore fields it does not know.
* A release without `runtime-dependencies.json`, or with a `schema` above the one the launcher knows, is taken to need `dxcompiler.dll` and `dxil.dll`, as releases did before the manifest.
* A file a later release no longer lists is removed when that release is installed.

### Optional material profiles for launchers

Look for the separate `material-profiles.json` asset in the **same release**
as the runtime. Profiles are INI data and are independent of the DLL list in
`runtime-dependencies.json`. Older releases may have no profile manifest.
For manual installation see [RabbitFX material profiles](INSTALLATION.md#rabbitfx-material-profiles).

| Schema 1 field | Meaning |
| --- | --- |
| `schema` | Integer `1` |
| `dllSha256` | SHA-256 of the exact release `d3d11.dll` |
| `profiles[]` | One entry per supported importer |
| `profiles[].importer` | Uppercase importer ID such as `EFMI` |
| `profiles[].asset` | Release asset name `NativeMaterials-<importer>.zip` |
| `profiles[].size`, `profiles[].sha256` | Byte count and SHA-256 of the complete ZIP |
| `profiles[].files[]` | Each file has a relative `path`, uncompressed byte `size` and `sha256` |

Digests are lowercase hexadecimal over the file bytes. Paths use forward slashes.
The DLL reads the INIs through its ordinary include mechanism. It does not
require the manifest on disk. A launcher can use the following installation sequence.

1. Verify the release tag, manifest, ZIP and DLL against the same build
   provenance. Require the DLL digest to match `dllSha256` before managing
   files automatically. Skip automatic profile installation on an absent or
   unsupported schema, unknown importer or custom DLL mismatch.
2. Select exactly one entry for the importer. Verify the asset name, size
   and digest before unpacking. Require exactly the listed files, with no
   duplicates, links or extra entries. Schema 1 uses only
   `NativeMaterials/{RabbitFXProfiles,TexturePolicy,<importer>}.ini`.
   Check each file's size and digest before installation. Preserve the UTF-8
   bytes when writing the files.
3. Stage outside enabled INI folders. Install the directory under `Mods`
   or under a managed root such as `Core` with
   `include_recursive = Core\NativeMaterials` in `[Include]`. Use only one
   location. Check for existing manual installations and leave user modifications
   intact. Track ownership and hashes of managed files separately.
4. Switch the complete set with the runtime while the game is closed. Retain
   the previous set for rollback and remove only unchanged launcher-owned files
   on uninstall. Reloading INIs alone is supported through F10.

## Releasing

Releases are numbered on their own from 2.0.0 and tagged `vMAJOR.MINOR.PATCH`. Releases before 2.0.0 were tagged `vMAJOR.MINOR.PATCH-nhd.N` after the upstream release they built on, and took `3dmloader.dll` and `d3dcompiler_47.dll` from it. From 2.0.0 every release carries the whole runtime.

`tools/release-assets.ps1` checks the manifest against these rules and prints the paths of the assets to upload:

* `d3d11.dll` and `3dmloader.dll`, the injector library, from the build
* `d3dcompiler_47.dll`, `d3dx.ini`, `runtime-dependencies.json` and the listed libraries from `Dependencies`

Run the **Release** workflow from `master`. The workflow checks that the latest published release is in `master` history and uses `semantic-release` to calculate the version and notes from Conventional Commits. When the commits warrant a release, the run tags the selected commit, builds and attests the assets, and creates a draft with the generated notes. Publish the draft after reviewing it.

```powershell
gh workflow run release.yml --repo myparsleycat/XXMI-Libs-Package-Forked --ref master
```

If a run fails or leaves a tag without its draft or required assets, re-run the failed jobs in the original run to reuse its completed jobs. For older releases with two runs, the original `master` run summary links to the tag run.

If `master` moves while a release is waiting to be planned or tagged, start a new **Release** run from `master`. A retry for a tag that was already created uses its original commit.

Each annotated release tag records the ZIP assets selected from the latest published release when the tag was created. Uploads and draft checks use that tag's list. If a source asset is deleted before it reaches the draft, a retry reports the failed download for the recorded asset.

The `NativeMaterials-*.zip` names are reserved. The build runs
`python tools/package_materials.py release` after staging the DLL. It regenerates
these archives and `material-profiles.json` from the tagged source before
attestation. After each upload, the workflow compares the size and SHA-256
of every uploaded asset with the staged file. For pending drafts with
`tools/material-importers.json` in the tagged source, release planning
checks the downloaded manifest against the tag's importer list and the
uploaded DLL and profile ZIP digests. A mismatch blocks the next release.
Other ZIP assets continue to follow the recorded carry-over list.

The `release.yml` workflow signs from `master` and attests the tag name through the `xxmi-release-tag` subject. Deploy a Nahida Desktop version that verifies this provenance before publishing the first release built by `release.yml`. The **Release workflow dispatch only** Actions policy for the old workflow also blocks `push` runs when a tag points to a historical commit with the old trigger.

### Resetting an unfinished release

GitHub Actions allows reruns for [30 days after the initial run](https://docs.github.com/en/actions/how-tos/manage-workflow-runs/re-run-workflows-and-jobs). Use this procedure when that window has closed or an unfinished tag has no recorded ZIP list.

1. In **Releases**, confirm the version has either a draft or no release, and in **Actions**, confirm there is no active run for that release. If the release was published, keep its tag and use the next release for any changes.
2. Check for higher release version tags. If any exist, compare the later drafts or published releases and their release notes with the changes intended for the unfinished version. Resolve any omissions through a later draft or a follow-up release before deciding whether to remove the older tag. Continue with the reset below only when there are no later release tags.
3. Record the tag, its commit SHA and its annotation. Save any draft notes or assets you need. Delete the draft in **Releases** if it exists, then [delete only the unpublished tag](https://docs.github.com/en/get-started/using-git/pushing-commits-to-a-remote-repository#deleting-a-remote-branch-or-tag) from the fork. For example, if `origin` points to this fork and the unfinished tag is `v2.1.1`, run `git push origin --delete refs/tags/v2.1.1`.
4. Start **Release** from `master`. The workflow recalculates the version and notes from the current history and records the ZIP assets for the new tag. Check the new draft before publishing it.

A new library goes into `Dependencies` and into the manifest in the same commit as the code that loads it.
