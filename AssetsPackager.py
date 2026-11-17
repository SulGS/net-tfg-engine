import os
import sys
import struct
import argparse
import tempfile
from collections import defaultdict

import hashlib

try:
    import zstandard
except ImportError:
    sys.exit("AssetsPackager: the 'zstandard' Python package is required (pip install zstandard)")

# Bin: "ASPK", u32 VERSION, u32 count, count x (u64 id, u64 offset, u64 storedSize, u64 rawSize), then the data blob.
# Index: "AIDX", u32 IDX_VERSION, u32 count, count x (u64 id, u32 binId, u64 offset, u64 storedSize, u64 rawSize),
# u32 binCount, binCount x (u32 binId, u16 nameLen, name). Each asset is a Zstd frame (stored = frame, raw = decompressed).
MAGIC = b"ASPK"
VERSION = 3
IDX_MAGIC = b"AIDX"
IDX_VERSION = 3

DEFAULT_LEVEL = 19

# ---------------------------------------------------------------------------------------------------------------------
# Precompressed textures for .glb meshes.
#
# The engine used to decode each glb's PNG/JPEG at load, build the mip chain on the CPU and hand RGBA to the driver with
# a BPTC internal format, i.e. the DRIVER encoded BC7 on the render thread (very slow for 4096^2 textures). Now every
# .glb with images is packed as an "NTMB" container: the glb WITHOUT its image bytes (geometry and materials only) plus
# each image BC7-encoded at its original size with its whole mip chain. Nothing is stored twice. Layout, little endian:
#   "NTMB", u32 version, u64 glbSize, glb bytes, u32 imageCount, imageCount x {
#       i32 imageIndex, u32 sourceWidth, u32 sourceHeight, u32 levelCount, levelCount x { u32 byteSize, bytes } }
# Level 0 is the largest stored level (the source size unless --max-texture-size caps it); levels go down to 1x1.
# Blocks are BC7 (16 bytes per 4x4), row-major. Read by MeshBufferLoader (NetTFGEngine/Source/OpenGL/MeshBufferLoader.hpp).
#
# Encoder: etcpak's BC7 (bc7enc, all modes). Required, like numpy and Pillow: pip install etcpak numpy pillow.
# ---------------------------------------------------------------------------------------------------------------------
NTMB_MAGIC = b"NTMB"
NTMB_VERSION = 1
DEFAULT_MAX_TEXTURE_SIZE = 0   # 0 = keep the source size

import io
import json

try:
    import numpy as np
    from PIL import Image
    import etcpak
except ImportError as e:
    sys.exit(f"AssetsPackager: {e.name} is required to BC7-encode the .glb textures (pip install etcpak numpy pillow)")

ETCPAK_VERSION = getattr(etcpak, "__version__", "?")


def bc7_encode(rgba):
    """BC7 blocks of a HxWx4 uint8 image (any size: padded to whole 4x4 blocks by repeating the edge)."""
    h, w = rgba.shape[:2]
    ph, pw = (-h) % 4, (-w) % 4
    if ph or pw:
        rgba = np.pad(rgba, ((0, ph), (0, pw), (0, 0)), mode="edge")
    H, W = rgba.shape[:2]
    return etcpak.compress_bc7(np.ascontiguousarray(rgba).tobytes(), W, H, None)


def strip_glb_images(doc, binary):
    """GLB bytes of `doc` with the images' bytes removed from the BIN chunk (they live in the container as BC7).

    Every other bufferView is kept at a new, compacted offset (4-byte aligned) so no index anywhere changes; each image's
    bufferView becomes a 1-byte view at offset 0 (tinygltf still hands it to the engine's image callback, which ignores it)."""
    image_views = {img["bufferView"] for img in doc.get("images", []) if "bufferView" in img}
    views = doc.get("bufferViews", [])
    new_bin = bytearray()
    for i, view in enumerate(views):
        if i in image_views or view.get("buffer", 0) != 0:
            continue
        start = view.get("byteOffset", 0)
        new_bin += b"\0" * ((-len(new_bin)) % 4)
        view["byteOffset"] = len(new_bin)
        new_bin += binary[start:start + view["byteLength"]]
    if not new_bin:
        new_bin += b"\0"
    for i in image_views:
        views[i]["byteOffset"] = 0
        views[i]["byteLength"] = 1
        views[i].pop("byteStride", None)
    new_bin += b"\0" * ((-len(new_bin)) % 4)
    doc["buffers"][0]["byteLength"] = len(new_bin)

    js = json.dumps(doc, separators=(",", ":")).encode("utf-8")
    js += b" " * ((-len(js)) % 4)
    total = 12 + 8 + len(js) + 8 + len(new_bin)
    out = bytearray(b"glTF") + struct.pack("<II", 2, total)
    out += struct.pack("<II", len(js), 0x4E4F534A) + js
    out += struct.pack("<II", len(new_bin), 0x004E4942) + new_bin
    return bytes(out)

def _to_linear(a):
    f = a / 255.0
    return f * f   # same approximation as MeshBufferLoader's ToLinear/ToSRGB


def _mip_chain(rgba, srgb):
    """Whole chain down to 1x1 with the 2x2 box (edge-clamped, gamma-aware for sRGB colour) MeshBufferLoader used."""
    levels = [rgba]
    cur = rgba.astype(np.float32)
    lin = cur.copy()
    if srgb:
        lin[..., :3] = _to_linear(cur[..., :3])
    while lin.shape[0] > 1 or lin.shape[1] > 1:
        # GL's chain: next = max(1, size / 2) (an odd last row/column is dropped), samples 2x and 2x+1 clamped to the
        # edge, exactly as MeshBufferLoader built it. The engine checks each level's byte size against this.
        hh, ww = lin.shape[:2]
        nh, nw = max(1, hh // 2), max(1, ww // 2)
        r0 = lin[0:2 * nh:2] if hh > 1 else lin
        r1 = lin[1:2 * nh:2] if hh > 1 else lin
        lin = 0.5 * (r0 + r1)
        c0 = lin[:, 0:2 * nw:2] if ww > 1 else lin
        c1 = lin[:, 1:2 * nw:2] if ww > 1 else lin
        lin = 0.5 * (c0 + c1)
        out = lin.copy()
        if srgb:
            out[..., :3] = np.sqrt(np.clip(out[..., :3], 0.0, 1.0)) * 255.0
        levels.append(np.clip(np.round(out), 0, 255).astype(np.uint8))
    return levels


def _parse_glb(data):
    if len(data) < 20 or data[:4] != b"glTF":
        return None, None
    json_len, json_type = struct.unpack_from("<II", data, 12)
    if json_type != 0x4E4F534A:
        return None, None
    doc = json.loads(data[20:20 + json_len].decode("utf-8"))
    off = 20 + json_len
    binary = b""
    if off + 8 <= len(data):
        bin_len, bin_type = struct.unpack_from("<II", data, off)
        if bin_type == 0x004E4942:
            binary = data[off + 8:off + 8 + bin_len]
    return doc, binary


def build_ntmb(name, data, max_size):
    """The glb wrapped with its images precompressed, or None to pack the glb as it is."""
    doc, binary = _parse_glb(data)
    if doc is None:
        return None
    images = doc.get("images", [])
    textures = doc.get("textures", [])
    if not images:
        return None

    # Images used as base colour get gamma-aware mips (as MeshBufferLoader does for its sRGB textures).
    srgb_images = set()
    for mat in doc.get("materials", []):
        tex = mat.get("pbrMetallicRoughness", {}).get("baseColorTexture")
        if tex is not None and 0 <= tex.get("index", -1) < len(textures):
            src = textures[tex["index"]].get("source")
            if src is not None:
                srgb_images.add(src)

    # The engine skips decoding every image of a container: an image outside the BIN chunk (uri) couldn't be loaded.
    if any("bufferView" not in img for img in images):
        return None

    records = []
    for i, img in enumerate(images):
        view_index = img["bufferView"]
        view = doc["bufferViews"][view_index]
        start = view.get("byteOffset", 0)
        raw = binary[start:start + view["byteLength"]]
        src = np.asarray(Image.open(io.BytesIO(raw)).convert("RGBA"))
        sh, sw = src.shape[:2]
        chain = _mip_chain(src, i in srgb_images)
        while max_size > 0 and len(chain) > 1 and max(chain[0].shape[:2]) > max_size:
            chain.pop(0)
        blocks = [bc7_encode(level) for level in chain]
        records.append((i, sw, sh, blocks))
        print(f"  BC7 {name} image {i}: {sw}x{sh} -> {chain[0].shape[1]}x{chain[0].shape[0]}, {len(chain)} levels")

    if not records:
        return None
    glb = strip_glb_images(doc, binary)
    out = bytearray()
    out += NTMB_MAGIC
    out += struct.pack("<IQ", NTMB_VERSION, len(glb))
    out += glb
    out += struct.pack("<I", len(records))
    for index, sw, sh, blocks in records:
        out += struct.pack("<iIII", index, sw, sh, len(blocks))
        for b in blocks:
            out += struct.pack("<I", len(b))
            out += b
    return bytes(out)


def transform_asset(logical_path, data, max_texture_size):
    if logical_path.lower().endswith(".glb"):
        try:
            wrapped = build_ntmb(logical_path, data, max_texture_size)
        except Exception as e:
            sys.exit(f"AssetsPackager: BC7 encoding of {logical_path} failed: {e}")
        if wrapped is not None:
            return wrapped
    return data


def hash_asset(path: str) -> int:
    path = path.replace("\\", "/")
    digest = hashlib.md5(path.encode("utf-8")).digest()
    return int.from_bytes(digest[:8], byteorder="little", signed=False)


def collect_ntfg_files(root):
    scenes = {}
    for base, _, files in os.walk(root):
        for f in files:
            if f.endswith(".ntfg"):
                scene = os.path.splitext(f)[0]
                scenes[scene] = os.path.join(base, f)
    return scenes

def read_scene_assets(ntfg_path):
    assets = []
    with open(ntfg_path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                assets.append(line.replace("\\", "/"))
    return assets

def pack_bin(bin_name, assets, asset_root, out_dir, cctx, max_texture_size):
    entries = []
    data_blob = bytearray()

    for asset in assets:
        full_path = os.path.join(asset_root, asset)
        with open(full_path, "rb") as f:
            data = f.read()

        logical_path = asset.replace("\\", "/")
        asset_id = hash_asset(logical_path)
        data = transform_asset(logical_path, data, max_texture_size)

        stored = cctx.compress(data)
        print(f"Packing: {logical_path}  {len(data)} -> {len(stored)}")

        entries.append({
            "asset_id": asset_id,
            "offset": len(data_blob),
            "size": len(stored),
            "raw_size": len(data),
        })

        data_blob.extend(stored)

    out_path = os.path.join(out_dir, bin_name)
    with open(out_path, "wb") as out:
        out.write(MAGIC)
        out.write(struct.pack("<I", VERSION))
        out.write(struct.pack("<I", len(entries)))

        for e in entries:
            out.write(struct.pack("<QQQQ", e["asset_id"], e["offset"], e["size"], e["raw_size"]))

        out.write(data_blob)

    return entries


def inputs_stamp(scenes, scene_assets, asset_root, level, max_texture_size):
    """Fingerprint of everything the output depends on, so an unchanged asset set isn't recompressed on every build."""
    h = hashlib.sha256()
    h.update(f"{VERSION}/{IDX_VERSION}/{level}/{zstandard.__version__}/{max_texture_size}/{ETCPAK_VERSION}".encode())
    with open(os.path.abspath(__file__), "rb") as f:
        h.update(f.read())

    files = set(scenes.values())
    for assets in scene_assets.values():
        files.update(os.path.join(asset_root, a) for a in assets)
    for path in sorted(files):
        st = os.stat(path)
        h.update(f"{path}|{st.st_size}|{st.st_mtime_ns}".encode())
    return h.hexdigest()

def stamp_path(output_dir):
    # Kept out of the output folder so it never ends up in a shipped build.
    key = hashlib.sha1(os.path.abspath(output_dir).encode("utf-8")).hexdigest()[:16]
    return os.path.join(tempfile.gettempdir(), "nettfg-assets", key + ".stamp")


def main(asset_root, output_dir, level=DEFAULT_LEVEL, force=False, max_texture_size=DEFAULT_MAX_TEXTURE_SIZE):
    os.makedirs(output_dir, exist_ok=True)

    scenes = collect_ntfg_files(asset_root)

    # Compute usage across scenes to find shared assets
    usage = defaultdict(set)
    scene_assets = {}
    for scene, ntfg in scenes.items():
        assets = read_scene_assets(ntfg)
        scene_assets[scene] = assets
        for a in assets:
            usage[a].add(scene)

    shared_assets = [a for a, s in usage.items() if len(s) > 1]
    scene_only = {
        scene: [a for a in assets if a not in shared_assets]
        for scene, assets in scene_assets.items()
    }

    expected_bins = ["assets.idx"]
    if shared_assets:
        expected_bins.append("shared.bin")
    expected_bins += [f"{scene}.bin" for scene in scene_only]

    stamp_file = stamp_path(output_dir)
    stamp = inputs_stamp(scenes, scene_assets, asset_root, level, max_texture_size)
    if not force and all(os.path.exists(os.path.join(output_dir, n)) for n in expected_bins):
        try:
            with open(stamp_file, "r") as f:
                if f.read().strip() == stamp:
                    print("Assets up to date, skipping packing (use --force to repack)")
                    return
        except OSError:
            pass

    # threads=-1: one worker per core. Large assets (tens of MB) dominate the pack time.
    cctx = zstandard.ZstdCompressor(level=level, threads=-1)

    asset_index = []  # (asset_id, bin_id, offset, stored_size, raw_size)
    bin_ids = {}
    next_bin_id = 0

    def pack(bin_name, assets):
        nonlocal next_bin_id
        bin_ids[bin_name] = next_bin_id
        next_bin_id += 1

        entries = pack_bin(bin_name, assets, asset_root, output_dir, cctx, max_texture_size)
        for e in entries:
            asset_index.append((
                e["asset_id"],
                bin_ids[bin_name],
                e["offset"],
                e["size"],
                e["raw_size"]
            ))

    if shared_assets:
        pack("shared.bin", shared_assets)

    for scene, assets in scene_only.items():
        pack(f"{scene}.bin", assets)


    # Write index (C++ compatible)
    idx_path = os.path.join(output_dir, "assets.idx")
    with open(idx_path, "wb") as out:
        out.write(IDX_MAGIC)
        out.write(struct.pack("<I", IDX_VERSION))
        out.write(struct.pack("<I", len(asset_index)))

        for asset_id, bin_id, offset, size, raw_size in asset_index:
            out.write(struct.pack(
                "<Q I Q Q Q",
                asset_id,
                bin_id,
                offset,
                size,
                raw_size
            ))

        # Bin table after the entries: maps the numbering above to bin names. Ids alone don't identify bins, and the
        # engine's load-order numbering only matched this one by luck (worked with two scenes, a third broke it).
        out.write(struct.pack("<I", len(bin_ids)))
        for bin_name, bin_id in bin_ids.items():
            raw_name = bin_name.encode("utf-8")
            out.write(struct.pack("<I H", bin_id, len(raw_name)))
            out.write(raw_name)

    total_raw = sum(e[4] for e in asset_index)
    total_stored = sum(e[3] for e in asset_index)
    print(f"Packed {len(asset_index)} assets: {total_raw} -> {total_stored} bytes")
    print(f"Bins created: {len(bin_ids)}")

    try:
        os.makedirs(os.path.dirname(stamp_file), exist_ok=True)
        with open(stamp_file, "w") as f:
            f.write(stamp)
    except OSError:
        pass  # only costs a repack next build

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("assets", help="Assets root directory")
    parser.add_argument("output", help="Output directory")
    parser.add_argument("--level", type=int, default=DEFAULT_LEVEL, help=f"Zstd compression level (default {DEFAULT_LEVEL})")
    parser.add_argument("--force", action="store_true", help="Repack even if the inputs haven't changed")
    parser.add_argument("--max-texture-size", type=int, default=DEFAULT_MAX_TEXTURE_SIZE,
                        help="Optional cap on the largest stored mip of .glb textures (default 0 = the source size)")
    args = parser.parse_args()
    main(args.assets, args.output, args.level, args.force, args.max_texture_size)
