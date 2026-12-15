import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { test } from 'node:test';
import { verifyMaterialAssets } from './materials.mjs';

test('draft profiles must match the tagged importers and uploaded build', () => {
    const dllSha256 = 'a'.repeat(64);
    const profile = { importer: 'EFMI', asset: 'NativeMaterials-EFMI.zip', size: 120, sha256: 'b'.repeat(64) };
    const data = Buffer.from(JSON.stringify({ schema: 1, dllSha256, profiles: [profile] }));
    const assets = new Map([
        ['material-profiles.json', { size: data.length, digest: 'sha256:' + createHash('sha256').update(data).digest('hex') }],
        ['d3d11.dll', { digest: 'sha256:' + dllSha256 }],
        [profile.asset, { size: profile.size, digest: 'sha256:' + profile.sha256 }],
    ]);
    verifyMaterialAssets(['EFMI'], assets, data);
    for (const [name, change] of [
        ['d3d11.dll', { digest: 'sha256:' + 'c'.repeat(64) }],
        [profile.asset, { size: 119 }],
        [profile.asset, { digest: 'sha256:' + 'd'.repeat(64) }],
        ['material-profiles.json', { digest: 'sha256:' + 'e'.repeat(64) }],
    ]) {
        const mixed = new Map(assets);
        mixed.set(name, { ...assets.get(name), ...change });
        assert.throws(() => verifyMaterialAssets(['EFMI'], mixed, data), name);
    }
    assert.throws(() => verifyMaterialAssets([], assets, data));
});
