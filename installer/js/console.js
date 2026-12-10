// The console the package is for (config.consoles): which release assets it takes.

/** The config and edition as run() expects them, with the NRO and settings file of the chosen console. */
export function forConsole(config, edition, consoleId) {
  const c = config.consoles.find((x) => x.id === consoleId);
  if (!c) throw new Error(`unknown console ${consoleId}`);
  return {
    config: { ...config, build: { ...config.build, toml: c.toml, tomlAsset: c.toml } },
    edition: { ...edition, nro: edition[c.nroKey] },
  };
}

/**
 * Whether the published release has what the console needs for this edition. `assets` is manifest.json's list;
 * null (no manifest: a local copy of the page) means unknown, which counts as available.
 */
export function isPublished(config, edition, consoleId, assets) {
  const c = config.consoles.find((x) => x.id === consoleId);
  if (!c || !edition[c.nroKey]) return false;
  return !assets || Boolean(assets[edition[c.nroKey]] && assets[c.toml]);
}
