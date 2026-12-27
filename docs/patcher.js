(() => {
  const EXPECTED_SHA1 = "6D4F10A8B10E10DBE624CB23CF03B88BB8252973";
  const EXPECTED_SIZE = 1048576; // 1 MB US 1.0 SNES ROM

  const dropzone = document.getElementById("dropzone");
  const romInput = document.getElementById("rom-input");
  const dropTitle = document.getElementById("drop-title");
  const statusEl = document.getElementById("status");
  const progressWrap = document.getElementById("progress-wrap");
  const progressBar = document.getElementById("progress-bar");
  const buildBtn = document.getElementById("build-btn");
  const logEl = document.getElementById("log");

  let verifiedRom = null;
  let pyodideInstance = null;

  function setStatus(kind, html) {
    statusEl.className = `status visible ${kind}`;
    statusEl.innerHTML = html;
  }

  function setProgress(pct) {
    progressWrap.classList.add("visible");
    progressBar.style.width = `${Math.max(0, Math.min(100, pct))}%`;
  }

  function appendLog(msg) {
    logEl.classList.add("visible");
    logEl.textContent += msg + "\n";
    logEl.scrollTop = logEl.scrollHeight;
  }

  async function sha1Hex(bytes) {
    const hashBuf = await crypto.subtle.digest("SHA-1", bytes);
    return Array.from(new Uint8Array(hashBuf))
      .map((b) => b.toString(16).padStart(2, "0"))
      .join("")
      .toUpperCase();
  }

  async function handleFile(file) {
    verifiedRom = null;
    buildBtn.disabled = true;
    logEl.textContent = "";
    logEl.classList.remove("visible");

    if (!file) return;
    dropTitle.textContent = file.name;

    let bytes = new Uint8Array(await file.arrayBuffer());
    // Strip 512-byte SMC copier header if present.
    if (bytes.length === EXPECTED_SIZE + 512) {
      bytes = bytes.slice(512);
    }

    const digest = await sha1Hex(bytes);
    if (bytes.length !== EXPECTED_SIZE || digest !== EXPECTED_SHA1) {
      setStatus(
        "err",
        `ROM hash mismatch.<br>Expected US 1.0 SHA-1: <code>${EXPECTED_SHA1}</code><br>` +
          `Got (${bytes.length.toLocaleString()} bytes): <code>${digest}</code>`
      );
      return;
    }

    verifiedRom = bytes;
    buildBtn.disabled = false;
    setStatus(
      "ok",
      `Verified US 1.0 base ROM.<br>SHA-1: <code>${digest}</code>`
    );
  }

  // Build a DragonFS 2.0 image containing a single file: "zelda3_assets.dat".
  // Matches libdragon's mkdfs binary layout bit-for-bit.
  function buildDragonFs(assetsDat) {
    const headerSize = 0x200; // 2x 256-byte sectors (root + single file entry)
    const paddedFileSize = (assetsDat.length + 0xff) & ~0xff;
    // DragonFS 2.0 root entry stores total_data_sectors_bytes (0x200 + paddedFileSize)
    // at 0x00fc, and mkdfs appends one trailing 512-byte sector padding.
    const totalSize = headerSize + paddedFileSize + 0x200;
    const dfs = new Uint8Array(totalSize);
    const dv = new DataView(dfs.buffer);

    // Sector 0: Root directory / DragonFS 2.0 header
    const idxOff = headerSize + paddedFileSize;
    dv.setUint32(0x0000, 0x00000018, false);
    dv.setUint32(0x0004, 0xffffffff, false);
    const magic = "DragonFS 2.0";
    for (let i = 0; i < magic.length; i++) dfs[0x0008 + i] = magic.charCodeAt(i);
    dv.setUint32(0x00fc, idxOff, false);

    // Sector 1: File entry for "zelda3_assets.dat"
    dv.setUint32(0x0100, 0x00000000, false); // flags=file, next=0
    dv.setUint32(0x0104, assetsDat.length >>> 0, false);
    const fname = "zelda3_assets.dat";
    for (let i = 0; i < fname.length; i++) dfs[0x0108 + i] = fname.charCodeAt(i);
    dv.setUint32(0x01fc, headerSize, false); // file data offset = 0x200

    // File payload
    dfs.set(assetsDat, headerSize);

    // Trailing DragonFS 2.0 fast-lookup index (2 sectors at idxOff)
    dv.setUint32(idxOff + 0x00, 0x00000001, false); // 1 file
    dv.setUint32(idxOff + 0x04, idxOff + 0x100, false); // string table offset
    dv.setUint32(idxOff + 0x08, 0x3b871016, false); // DragonFS hash of "zelda3_assets.dat"
    dv.setUint32(idxOff + 0x0c, 0x01200000, false);
    dv.setUint32(idxOff + 0x10, headerSize, false); // file data offset
    dv.setUint32(idxOff + 0x14, assetsDat.length >>> 0, false);
    for (let i = 0; i < fname.length; i++) dfs[idxOff + 0x100 + i] = fname.charCodeAt(i);
    return dfs;
  }

  function assembleN64Rom(baseRom, assetsDat) {
    const dfs = buildDragonFs(assetsDat);
    const rawLen = baseRom.length + dfs.length;
    // Match n64tool alignment (32 KB boundary).
    // Note: N64 IPL3 CRC covers 0x1000..0x101000, which lies entirely inside
    // zelda64_base.z64 (> 1.3 MB), so the header checksum is already exact.
    const finalLen = (rawLen + 0x7fff) & ~0x7fff;
    const rom = new Uint8Array(finalLen);
    rom.set(baseRom, 0);
    rom.set(dfs, baseRom.length);
    return rom;
  }

  function downloadBlob(bytes, filename) {
    const blob = new Blob([bytes], { type: "application/octet-stream" });
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = filename;
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 5000);
  }

  async function buildRom() {
    if (!verifiedRom) return;
    buildBtn.disabled = true;
    logEl.textContent = "";

    try {
      setStatus("info", "Loading Python WebAssembly runtime (Pyodide)...");
      setProgress(10);
      if (!pyodideInstance) {
        appendLog("Initializing Pyodide...");
        pyodideInstance = await loadPyodide({
          stdout: (s) => appendLog(s),
          stderr: (s) => appendLog(s),
        });
        setProgress(28);
        appendLog("Loading Pillow and PyYAML packages...");
        await pyodideInstance.loadPackage(["pillow", "pyyaml"]);
      }

      setStatus("info", "Fetching zelda3-n64 base ROM and extractor scripts...");
      setProgress(42);
      const [baseResp, scriptsResp] = await Promise.all([
        fetch("zelda64_base.z64"),
        fetch("assets_scripts.zip"),
      ]);
      if (!baseResp.ok) throw new Error(`Failed to fetch zelda64_base.z64 (${baseResp.status})`);
      if (!scriptsResp.ok) throw new Error(`Failed to fetch assets_scripts.zip (${scriptsResp.status})`);

      const baseRom = new Uint8Array(await baseResp.arrayBuffer());
      const scriptsZip = new Uint8Array(await scriptsResp.arrayBuffer());
      appendLog(`Loaded base ROM (${baseRom.length.toLocaleString()} bytes) and scripts (${scriptsZip.length.toLocaleString()} bytes).`);

      setStatus("info", "Extracting and compiling game assets from your ROM...");
      setProgress(58);
      pyodideInstance.FS.mkdirTree("/zelda64/assets/sprites");
      pyodideInstance.FS.writeFile("/zelda64/zelda3.sfc", verifiedRom);
      pyodideInstance.FS.writeFile("/zelda64/assets_scripts.zip", scriptsZip);

      await pyodideInstance.runPythonAsync(`
import os, sys, zipfile
with zipfile.ZipFile("/zelda64/assets_scripts.zip", "r") as zf:
    zf.extractall("/zelda64")
os.chdir("/zelda64/assets")
if "/zelda64/assets" not in sys.path:
    sys.path.insert(0, "/zelda64/assets")
for mod in ("util", "extract_resources", "compile_resources", "tables", "sprite_sheets", "text_compression", "compile_music", "decode_music", "extract_music"):
    sys.modules.pop(mod, None)
import util
util.load_rom("/zelda64/zelda3.sfc")
import extract_resources
extract_resources.main()
import compile_resources
class Args:
    languages = None
    sprites_from_png = False
    print_assets_header = False
compile_resources.main(Args())
`);

      setProgress(86);
      const assetsDat = pyodideInstance.FS.readFile("/zelda64/zelda3_assets.dat");
      appendLog(`Generated zelda3_assets.dat (${assetsDat.length.toLocaleString()} bytes).`);

      setStatus("info", "Packing DragonFS and assembling zelda3_n64.z64...");
      const finalRom = assembleN64Rom(baseRom, assetsDat);
      setProgress(100);
      appendLog(`Built zelda3_n64.z64 (${finalRom.length.toLocaleString()} bytes).`);

      downloadBlob(finalRom, "zelda3_n64.z64");
      setStatus(
        "ok",
        `Done! Downloaded <code>zelda3_n64.z64</code> (${(finalRom.length / 1048576).toFixed(2)} MB).`
      );
    } catch (err) {
      console.error(err);
      appendLog(`ERROR: ${err.message || err}`);
      setStatus("err", `Build failed: ${err.message || err}`);
    } finally {
      buildBtn.disabled = !verifiedRom;
    }
  }

  romInput.addEventListener("change", (e) => handleFile(e.target.files[0]));
  dropzone.addEventListener("dragover", (e) => {
    e.preventDefault();
    dropzone.classList.add("dragover");
  });
  dropzone.addEventListener("dragleave", () => dropzone.classList.remove("dragover"));
  dropzone.addEventListener("drop", (e) => {
    e.preventDefault();
    dropzone.classList.remove("dragover");
    if (e.dataTransfer.files.length > 0) handleFile(e.dataTransfer.files[0]);
  });
  buildBtn.addEventListener("click", buildRom);
})();
