import { execFileSync } from 'node:child_process';
import { appendFile, readFile, writeFile } from 'node:fs/promises';
import { join } from 'node:path';
import process from 'node:process';
import semanticRelease, { getLogger, resolveConfig, resolveEnvCi } from '@semantic-release/core';
import { gt, prerelease, valid } from 'semver';

const { env, stdout, stderr } = process;
const repository = env.GITHUB_REPOSITORY;
const commit = env.GITHUB_SHA;

function run(command, ...args) {
    return execFileSync(command, args, { encoding: 'utf8' }).trim();
}

function requireCurrentMaster() {
    const [masterCommit] = run('git', 'ls-remote', '--exit-code', 'origin', 'refs/heads/master').split('\t');
    if (commit !== masterCommit) {
        throw new Error(`master moved from ${commit} to ${masterCommit}. Start a new Release run from master.`);
    }
}

function requireCompleteReleaseTags(publishedTag) {
    const tags = run('git', 'tag', '--merged', commit, '--sort=version:refname', '--list', 'v*')
        .split(/\r?\n/)
        .filter(tag => {
            const version = valid(tag.slice(1));
            return version && !prerelease(version) && gt(version, publishedTag);
        });
    const releases = new Map();
    const releaseRecords = run('gh', 'api', '--paginate', `repos/${repository}/releases?per_page=100`, '--jq',
        '.[] | {tag_name, draft, assets: [.assets[] | select(.state == "uploaded" and .size > 0) | .name]}');
    for (const line of releaseRecords.split(/\r?\n/).filter(Boolean)) {
        const release = JSON.parse(line);
        releases.set(release.tag_name, release);
    }

    let protectedName = [...releases.values()].some(release =>
        !release.draft && release.assets.includes('d3d11-nhd.dll'));
    const retry = 'Re-run the failed jobs or follow the release recovery procedure in docs/runtime-dependencies.md.';
    for (const tag of tags) {
        const release = releases.get(tag);
        if (!release) throw new Error(`Release tag ${tag} has no release draft. ${retry}`);
        if (!release.draft) continue;

        const manifest = JSON.parse(run('git', 'show', `${tag}:Dependencies/runtime-dependencies.json`));
        const declared = gt(tag, '4.4.0');
        if (declared) {
            const compatibility = JSON.parse(run('git', 'show', `${tag}:compatibility.json`));
            protectedName ||= compatibility.requires.length > 0 || release.assets.includes('d3d11-nhd.dll');
        }
        const dll = declared && protectedName ? 'd3d11-nhd.dll' : 'd3d11.dll';
        if (release.assets.includes(dll === 'd3d11.dll' ? 'd3d11-nhd.dll' : 'd3d11.dll')) {
            throw new Error(`Release draft ${tag} has a conflicting runtime asset. ${retry}`);
        }
        const requiredAssets = [
            dll, '3dmloader.dll', 'd3dcompiler_47.dll', 'd3dx.ini', 'runtime-dependencies.json',
            ...(declared ? ['compatibility.json'] : []),
            ...manifest.files.map(file => file.name),
        ];
        const uploadedAssets = new Set(release.assets);
        const missing = requiredAssets.filter(name => !uploadedAssets.has(name));
        if (missing.length) {
            throw new Error(`Release draft ${tag} has missing uploads for ${missing.join(', ')}. ${retry}`);
        }
    }
    return protectedName;
}

requireCurrentMaster();
const publishedTag = run('gh', 'release', 'view', '--repo', repository, '--json', 'tagName', '--jq', '.tagName');
try {
    run('git', 'merge-base', '--is-ancestor', `refs/tags/${publishedTag}`, commit);
} catch (error) {
    if (error.status !== 1) throw error;
    throw new Error(`The latest published release ${publishedTag} is outside the history of this master commit. Merge the release commit into master before starting Release.`);
}
requireCompleteReleaseTags(publishedTag);

const cwd = process.cwd();
const context = {
    cwd,
    env,
    stdout,
    stderr,
    envCi: resolveEnvCi({ cwd, env }),
    logger: getLogger({ stdout, stderr }),
};

const conventionalCommits = { preset: 'conventionalcommits', presetConfig: {} };
const { options, plugins } = await resolveConfig(context, {
    branches: ['master'],
    dryRun: true,
    tagFormat: 'v${version}',
    plugins: [
        ['@semantic-release/commit-analyzer', conventionalCommits],
        ['@semantic-release/release-notes-generator', conventionalCommits],
    ],
}, { buildPlugins: true });
const result = await semanticRelease({ context: { ...context, options }, plugins });
requireCurrentMaster();
// semantic-release can fetch tags that arrived after checkout.
const protectedName = requireCompleteReleaseTags(publishedTag);

if (result?.nextRelease) {
    const { gitHead, gitTag, notes } = result.nextRelease;
    if (gitHead !== commit) {
        throw new Error(`Release plan commit ${gitHead} differs from the selected commit ${commit}.`);
    }
    const declaration = join(env.RUNNER_TEMP, 'compatibility.json');
    run('python3', '-I', 'scripts/release_compatibility.py', repository, gitTag.slice(1), declaration);
    const compatibility = JSON.parse(await readFile(declaration, 'utf8'));
    const dll = protectedName || compatibility.requires.length ? 'd3d11-nhd.dll' : 'd3d11.dll';
    const instructions = (dll === 'd3d11.dll' ? '' :
        'Install d3d11-nhd.dll as d3d11.dll using a compatibility-aware Nahida Desktop build.\n\n') +
        'Use the original DX11 mod dependencies. Disable legacy NativeMaterials profiles. ' +
        `[Installation guide](https://github.com/${repository}/blob/${gitTag}/docs/INSTALLATION.md#dx11-mods-on-dx12-and-vulkan)`;
    await writeFile(join(env.RUNNER_TEMP, 'release-notes.md'), `${notes}\n\n${instructions}\n`, 'utf8');
    await appendFile(env.GITHUB_OUTPUT, `tag=${gitTag}\ndll=${dll}\n`, 'utf8');
}
