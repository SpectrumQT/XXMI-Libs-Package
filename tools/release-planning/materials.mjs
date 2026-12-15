import { createHash } from 'node:crypto';

export function verifyMaterialAssets(importers, assets, data) {
    const manifest = assets.get('material-profiles.json');
    if (manifest?.size !== data.length || manifest.digest !== 'sha256:' + createHash('sha256').update(data).digest('hex')) {
        throw new Error('Downloaded material-profiles.json does not match the release asset.');
    }
    const { schema, dllSha256, profiles } = JSON.parse(data);
    if (schema !== 1 || !Array.isArray(profiles) || profiles.length !== importers.length) {
        throw new Error('Invalid material profile schema or importer count.');
    }
    if (assets.get('d3d11.dll')?.digest !== 'sha256:' + dllSha256) {
        throw new Error('d3d11.dll does not match material-profiles.json.');
    }
    const expected = new Set(importers);
    for (const { importer, asset, size, sha256 } of profiles) {
        if (!expected.delete(importer) || asset !== `NativeMaterials-${importer}.zip`) {
            throw new Error(`Unexpected material profile for ${importer}.`);
        }
        const uploaded = assets.get(asset);
        if (!uploaded || uploaded.size !== size || uploaded.digest !== 'sha256:' + sha256) {
            throw new Error(`${asset} does not match material-profiles.json.`);
        }
    }
}
