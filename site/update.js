// Writes the firmware (firmware.bin, the app, at 0x10000, and boot_app0.bin at 0xE000, so the board starts it even
// after an update over WiFi put the running copy in the second slot) and never erases, so the settings (NVS) and the SD
// card stay. ESP Web Tools can't do this: it erases the whole device for firmware without Improv Serial. Used by the
// Install page's Update button and the Tools page's one-click sync.
// Channels: 'release', the newest release (firmware/); 'beta', the beta branch as it is now (firmware/beta/: the
// newest changes, before they're tested enough to release); or an older release by its tag, such as 'v1.12'
// (firmware/legacy/v1.12/, up to 15 before the newest, listed in firmware/legacy/versions.json).
import { ESPLoader, Transport } from 'https://cdn.jsdelivr.net/npm/esptool-js@0.6.0/+esm';

export function firmwareDir(channel = 'release') {
  if (channel === 'beta') return 'firmware/beta';
  if (/^v\d+(\.\d+)*$/.test(channel)) return `firmware/legacy/${channel}`;
  return 'firmware';
}

// The older releases Legacy offers, newest first: [{version: 'v1.12', date: '2026-10-27'}, ...]; [] if none.
export async function legacyVersions() {
  try {
    const r = await fetch('firmware/legacy/versions.json', { cache: 'no-store' });
    return r.ok ? (await r.json()).versions || [] : [];
  } catch (e) {
    return [];
  }
}

// The version a channel offers ("v1.4", or "v1.4-3-gabc1234" for beta), from the build; null if it can't be read
// (for beta: none has been built yet).
export async function latestVersion(channel = 'release') {
  try {
    const r = await fetch(`${firmwareDir(channel)}/update.json`, { cache: 'no-store' });
    return r.ok ? (await r.json()).version : null;
  } catch (e) {
    return null;
  }
}

// `port` must be closed (esptool opens it). status(text) gets the steps and the percentage.
export async function updateFirmware(port, status, channel = 'release') {
  const transport = new Transport(port);
  const loader = new ESPLoader({ transport, baudrate: 115200, enableTracing: false });  // 115200: no baud switch
  try {
    status('Connecting…');
    await loader.main();  // resets into the bootloader and starts the flasher
    status('Downloading…');
    const get = async name => {
      const resp = await fetch(`${firmwareDir(channel)}/${name}`, { cache: 'no-store' });
      if (!resp.ok) throw new Error(`download failed (${resp.status})`);
      return new Uint8Array(await resp.arrayBuffer());
    };
    const boot = await get('boot_app0.bin'), data = await get('firmware.bin');
    await loader.writeFlash({
      // the app first: if the cable comes out part way, the boot choice is unchanged
      fileArray: [{ data, address: 0x10000 }, { data: boot, address: 0xE000 }],
      flashSize: 'keep', flashMode: 'keep', flashFreq: 'keep', eraseAll: false, compress: true,
      reportProgress: (i, written, total) => { if (!i) status(`Updating… ${Math.floor(written * 100 / total)}%`); },
    });
    status('Restarting…');
    await transport.setRTS(true);
    await new Promise(r => setTimeout(r, 100));
    await loader.after();
  } finally {
    await transport.disconnect().catch(() => {});
  }
}
