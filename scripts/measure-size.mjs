/**
 * Measures what a consumer actually downloads, per entry point.
 *
 * ## Why this is a script and not a number in the README
 *
 * The README used to carry three sizes with no record of what was imported to
 * get them. When the worklet grew, there was no way to tell whether the
 * numbers had moved or whether the next person to measure was simply
 * importing something different. A size claim nobody can reproduce is a
 * number that quietly goes wrong.
 *
 * So the entry points live here, in `PROFILES`, and the README quotes this
 * script's output. Re-run it after anything that changes what a barrel pulls
 * in, and paste the table.
 *
 * ## Method
 *
 * Packs the real tarball, installs it into a throwaway project, and bundles
 * each entry with esbuild and no plugins. That is a consumer's build, not a
 * measurement of the repo: the `exports` map, `sideEffects: false` and the
 * published `dist` all get a say, and the in-repo suite is blind to every one
 * of them.
 *
 * Code splitting is on, and the number is the initial load: the entry chunk
 * plus every chunk it imports statically. A lazily imported path (insert
 * baking, for one) is a separate chunk that is fetched only when called,
 * which is what Vite, webpack and Rollup all do with a dynamic `import()`.
 * Measuring without splitting would charge every app for code it never runs.
 * Gzip is reported beside raw because that is what crosses the network.
 *
 * Run with `node scripts/measure-size.mjs` from this package.
 */
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { gzipSync } from 'node:zlib';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const pkg = resolve(dirname(fileURLToPath(import.meta.url)), '..');

/**
 * Each profile is a realistic shape of app, not a minimal import that would
 * flatter the number. "Theory only" is a music-theory tool with no audio;
 * "offline" is a renderer or an analysis job; "real time" is a full player.
 */
const PROFILES = [
  {
    label: '`audiocrate/theory` alone',
    note: 'a theory tool with no audio at all',
    source: `import { midiFromName, midiToFrequency, scaleNotes, chordNotes } from 'audiocrate/theory';
globalThis.out = [midiFromName('A4'), midiToFrequency(69), scaleNotes, chordNotes];`,
  },
  {
    label: 'Authoring AudioMaterials, no audio',
    note: 'an editor or server that builds and serializes graphs',
    source: `import { AudioMaterial, param, osc, env, filter, describeAudioMaterial } from 'audiocrate';
globalThis.out = [AudioMaterial, param, osc, env, filter, describeAudioMaterial];`,
  },
  {
    label: 'Scene playing clips, no materials',
    note: 'a sample player: tracks, clips, transport, spatial',
    source: `import { AudioScene, Track, Clip, Time } from 'audiocrate';
globalThis.out = [AudioScene, Track, Clip, Time];`,
  },
  {
    label: 'Real-time AudioMaterials, no scene',
    note: 'procedural sound effects, e.g. in a game',
    source: `import { WebAudioRenderer, AudioMaterial, param, osc, env, filter } from 'audiocrate';
globalThis.out = [WebAudioRenderer, AudioMaterial, param, osc, env, filter];`,
  },
  {
    label: 'Scene graph plus offline rendering',
    note: 'bounce and analysis, never plays live',
    source: `import { AudioScene, OfflineRenderer, osc, env, AudioMaterial } from 'audiocrate';
globalThis.out = [AudioScene, OfflineRenderer, osc, env, AudioMaterial];`,
  },
  {
    label: 'Everything including real-time audio',
    note: 'a full player: voices, worklet, spatial',
    source: `import { AudioScene, WebAudioRenderer, SpatialBus, crateWorkletUrls, osc, env, AudioMaterial } from 'audiocrate';
globalThis.out = [AudioScene, WebAudioRenderer, SpatialBus, crateWorkletUrls, osc, env, AudioMaterial];`,
  },
];

const run = (cmd, args, cwd) =>
  execFileSync(cmd, args, { cwd, encoding: 'utf8', stdio: ['ignore', 'pipe', 'pipe'] });

const dir = mkdtempSync(join(tmpdir(), 'audiocrate-size-'));
try {
  const packed = JSON.parse(run('npm', ['pack', '--json', '--pack-destination', dir], pkg));
  const tarball = join(dir, packed[0].filename);

  writeFileSync(join(dir, 'package.json'), JSON.stringify({ name: 'size', private: true, type: 'module' }));
  run('npm', ['install', '--silent', '--no-audit', '--no-fund', tarball], dir);

  const rows = [];
  for (const profile of PROFILES) {
    const name = `p${rows.length}`;
    const entry = join(dir, `${name}.mjs`);
    writeFileSync(entry, profile.source);
    const outdir = join(dir, `${name}-out`);
    const meta = join(dir, `${name}.meta.json`);
    run('npx', ['--yes', 'esbuild@0.25.12', entry, '--bundle', '--minify', '--splitting',
      '--format=esm', '--platform=browser', `--outdir=${outdir}`, `--metafile=${meta}`,
      '--log-level=error'], dir);
    const initial = initialLoad(JSON.parse(readFileSync(meta, 'utf8')), dir);
    rows.push({ ...profile, bytes: initial.length, gzip: gzipSync(initial, { level: 9 }).length });
  }

  const worklet = readFileSync(join(pkg, 'dist/crate-voice-processor.js'));
  const kb = (n) => `${(n / 1024).toFixed(n < 10240 ? 1 : 0)} KB`;

  process.stdout.write(`\ntarball: ${kb(packed[0].size)}, ${packed[0].entryCount} files\n`);
  process.stdout.write(`worklet: ${kb(worklet.length)}, ${kb(gzipSync(worklet, { level: 9 }).length)} gzip (inlined as a string)\n\n`);
  process.stdout.write('| What you import | Minified | Gzip |\n|---|---|---|\n');
  for (const row of rows) process.stdout.write(`| ${row.label} | ${kb(row.bytes)} | ${kb(row.gzip)} |\n`);
  process.stdout.write('\n');
  for (const row of rows) process.stdout.write(`  ${kb(row.bytes).padStart(8)}  ${row.note}\n`);
  process.stdout.write('\n');
} finally {
  rmSync(dir, { recursive: true, force: true });
}

/**
 * The bytes a page fetches before any lazy `import()` runs: the entry chunk
 * and, transitively, the chunks it imports statically.
 */
function initialLoad(metafile, cwd) {
  const seen = new Set();
  const visit = (path) => {
    if (seen.has(path)) return;
    seen.add(path);
    for (const dep of metafile.outputs[path].imports) {
      if (dep.kind === 'import-statement') visit(dep.path);
    }
  };
  const entry = Object.keys(metafile.outputs).find((p) => metafile.outputs[p].entryPoint);
  visit(entry);
  return Buffer.concat([...seen].map((p) => readFileSync(join(cwd, p))));
}
