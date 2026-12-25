// SPDX-License-Identifier: LGPL-2.1-or-later
// A window with text and WebGL in Electron, that is Chromium: many processes in
// a sandbox, fonts through DirectWrite, everything drawn with Direct3D 11.
const { app, BrowserWindow } = require('electron');

let failures = 0;
function check(ok, what, ...values) {
	if (ok)
		return;
	failures++;
	console.log('FAIL', what, ...values.map(v => JSON.stringify(v)));
}
function finish() {
	console.log(`Electron ${process.versions.electron} ${process.arch}: ${failures} failures`);
	app.exit(failures ? 1 : 0);
}

app.on('child-process-gone', (event, details) => check(false, 'process ended', details));
app.on('render-process-gone', (event, contents, details) => {
	check(false, 'renderer ended', details);
	finish();
});
setTimeout(() => { check(false, 'timeout'); finish(); }, 800e3);

app.whenReady().then(async () => {
	const window = new BrowserWindow({ width: 800, height: 600, x: 50, y: 50 });
	const contents = window.webContents;

	const page = new Promise(resolve => contents.on('console-message', (event, level, message) => {
		if (message.startsWith('{'))
			resolve(JSON.parse(message));
		else
			console.log('page:', message);
	}));
	await window.loadFile('index.html');
	const result = await page;
	check(result.frames >= 100, 'frames', result);
	check(/ANGLE.*Direct3D11/.test(result.renderer), 'renderer', result);
	check(result.pixel[0] + result.pixel[1] + result.pixel[2] > 200, 'triangle', result);
	// the widths of Arial and Courier New at 100 pixels
	check(Math.abs(result.sans - 66.7) < 1 && Math.abs(result.mono - 60) < 1, 'fonts', result);

	const status = app.getGPUFeatureStatus();
	check(status.gpu_compositing === 'enabled' && status.webgl === 'enabled', 'features', status);

	// what is in the window
	const image = await contents.capturePage(), size = image.getSize(), bitmap = image.toBitmap();
	const at = (x, y) => [...bitmap.subarray((y * size.width + x) * 4, (y * size.width + x) * 4 + 3)];
	check(size.width > 700 && size.height > 400, 'size', size);
	check(String(at(size.width - 20, 20)) === '255,240,232', 'background', at(size.width - 20, 20));
	const colors = new Set();
	for (let i = 0; i < bitmap.length; i += 4)
		colors.add(bitmap.readUInt32LE(i));
	check(colors.size > 100, 'colors', colors.size);

	const processes = app.getAppMetrics();
	for (const type of ['Browser', 'GPU', 'Tab'])
		check(processes.some(p => p.type === type), type, processes);
	finish();
});
