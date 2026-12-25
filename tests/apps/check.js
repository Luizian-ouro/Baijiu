// Run by the Windows version of Node.js.
const http = require('http'), fs = require('fs'), os = require('os'), path = require('path');
const { Worker } = require('worker_threads'), { execFile } = require('child_process');
const crypto = require('crypto'), zlib = require('zlib'), assert = require('assert');
const tests = {
  async http() {
    const server = http.createServer((q, r) => q.pipe(r));
    await new Promise(ok => server.listen(0, '127.0.0.1', ok));
    const url = `http://127.0.0.1:${server.address().port}/`;
    await Promise.all(Array.from({ length: 30 }, async (_, i) => {
      const body = crypto.randomBytes(20000 + i);
      const got = Buffer.from(await (await fetch(url, { method: 'POST', body })).arrayBuffer());
      assert(body.equals(got));
    }));
    server.closeAllConnections();
    server.close();
  },
  async workers() {
    const src = `const { parentPort: p } = require('worker_threads');
                 p.on('message', n => { let s = 0; for (let i = 0; i < n; i++) s += i; p.postMessage(s); p.close(); });`;
    const sums = await Promise.all([10, 1000, 100000].map(n => new Promise((ok, bad) => {
      const w = new Worker(src, { eval: true });
      w.on('message', ok).on('error', bad).postMessage(n);
    })));
    assert.deepStrictEqual(sums, [45, 499500, 4999950000]);
  },
  async files() {
    const dir = await fs.promises.mkdtemp(path.join(os.tmpdir(), 'lsw-'));
    await Promise.all(Array.from({ length: 50 }, (_, i) =>
      fs.promises.writeFile(path.join(dir, `f${i}`), 'x'.repeat(i))));
    const sizes = await Promise.all((await fs.promises.readdir(dir)).map(async f =>
      (await fs.promises.stat(path.join(dir, f))).size));
    assert.strictEqual(sizes.reduce((a, b) => a + b), 1225);
    await fs.promises.rm(dir, { recursive: true });
  },
  async child() {
    const out = await new Promise((ok, bad) => execFile(process.execPath,
      ['-p', '6*7'], (e, s) => e ? bad(e) : ok(s)));
    assert.strictEqual(out.trim(), '42');
  },
  async zlib() {
    const b = crypto.randomBytes(1000).toString('hex').repeat(200);
    assert.strictEqual(zlib.brotliDecompressSync(zlib.brotliCompressSync(b, {
      params: { [zlib.constants.BROTLI_PARAM_QUALITY]: 4 } })).toString(), b);
  },
};
(async () => {
  let bad = 0;
  for (const [name, test] of Object.entries(tests)) {
    try { await test(); console.log('ok   ' + name); }
    catch (e) { bad++; console.log('FAIL ' + name, e); }
  }
  console.log(`node ${process.version} ${process.platform}: ${bad} failures`);
  process.exitCode = bad;
})();
