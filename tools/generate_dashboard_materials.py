"""Build the optional dashboard sprite atlas from an installed Java client."""

import argparse
import base64
from functools import lru_cache
import gzip
import io
import json
from pathlib import Path
import re
from zipfile import ZipFile

from PIL import Image, ImageChops, ImageStat


ROOT = Path(__file__).resolve().parents[1]
GENERATED = ROOT / "main" / "generated"
ASSETS = "assets/minecraft/"
TILE = 16
COLUMNS = 32


def load_map_colors(folia):
    level = folia / "folia-server/src/minecraft/java/net/minecraft/world/level"
    palette = {
        key: int(rgb)
        for key, rgb in re.findall(
            r"(\w+)\s*=\s*new MapColor\(\d+,\s*(\d+)\)",
            (level / "material/MapColor.java").read_text(encoding="utf-8"),
        )
        if int(rgb)
    }
    registry = (level / "block/Blocks.java").read_text(encoding="utf-8")
    colors, copies = {}, {}
    for constant, body in re.findall(r"public static final Block (\w+)\s*=\s*([^;]+);", registry):
        name = constant.lower()
        color = re.search(r"(?:mapColor|logProperties)\(MapColor\.(\w+)", body)
        copy = re.search(r"of(?:Full|Legacy)?Copy\((\w+)\)", body)
        if color and color[1] in palette:
            colors[name] = palette[color[1]]
        elif "leavesProperties(" in body and "PLANT" in palette:
            colors[name] = palette["PLANT"]
        elif copy:
            copies[name] = copy[1].lower()
    for name, parent in copies.items():
        while parent in copies:
            parent = copies[parent]
        if parent in colors:
            colors[name] = colors[parent]
    return colors


def vanilla(reference):
    return reference.removeprefix("minecraft:")


class Atlas:
    def __init__(self, jar):
        self.jar = jar
        self.entries = {}
        self.images = []
        self.colors = []

    @lru_cache(maxsize=None)
    def document(self, path):
        try:
            return json.loads(self.jar.read(ASSETS + path + ".json"))
        except KeyError:
            return {}

    @lru_cache(maxsize=None)
    def model(self, ref):
        own = self.document("models/" + vanilla(ref))
        inherited, elements = self.model(own["parent"]) if "parent" in own else ({}, [])
        return inherited | own.get("textures", {}), own.get("elements", elements)

    def block_model(self, name):
        state = self.document("blockstates/" + name)
        variants = state.get("variants", {})
        if variants:
            keys = ("", "axis=y", "snowy=false")
            entry = next((variants[key] for key in keys if key in variants), next(iter(variants.values())))
        elif state.get("multipart"):
            entry = next((part["apply"] for part in state["multipart"] if "when" not in part),
                         state["multipart"][0]["apply"])
        else:
            return "block/" + name
        if isinstance(entry, list):
            entry = entry[0]
        return entry["model"]

    def texture(self, ref):
        if not ref or ref.startswith("#"):
            return None
        try:
            blob = self.jar.read(ASSETS + "textures/" + vanilla(ref) + ".png")
        except KeyError:
            return None
        with Image.open(io.BytesIO(blob)) as image:
            # Animated sprites are stacked vertically. Use the first frame.
            if image.height > image.width and image.height % image.width == 0:
                image = image.crop((0, 0, image.width, image.width))
            return image.convert("RGBA")

    def tile(self, ref, *, block=False, tint=None, overlay=None):
        key = (ref, block, tint, overlay)
        if key in self.entries:
            return self.entries[key]
        image = self.texture(ref)
        if image is None:
            return -1
        if tint:
            image = self.tinted(image, tint)
        if overlay:
            layer = self.texture(overlay)
            if layer and layer.size == image.size:
                image = Image.alpha_composite(image, self.tinted(layer, (126, 171, 84)))
        size = 8 if block else TILE
        image = image.resize((size, size), Image.Resampling.BOX)
        alpha = image.getchannel("A")
        red, green, blue = (round(value) for value in ImageStat.Stat(image.convert("RGB"), alpha).mean)
        index = len(self.images)
        self.images.append(image)
        self.colors.append((red << 16) | (green << 8) | blue)
        self.entries[key] = index
        return index

    @staticmethod
    def tinted(image, tint):
        rgb = ImageChops.multiply(image.convert("RGB"), Image.new("RGB", image.size, tint))
        rgb.putalpha(image.getchannel("A"))
        return rgb

    def block(self, name):
        textures, elements = self.model(self.block_model(name))

        def resolve(ref):
            seen = set()
            while ref and ref.startswith("#") and ref not in seen:
                seen.add(ref)
                ref = textures.get(ref[1:])
            return ref

        def face(direction, keys):
            candidates = [part["faces"][direction]["texture"] for part in elements
                          if direction in part.get("faces", {})]
            candidates += [textures.get(key) for key in keys]
            for ref in candidates:
                ref = resolve(ref)
                if ref:
                    return ref
            return "block/" + name

        if name == "grass_block":
            return (
                self.tile("block/grass_block_top", block=True, tint=(126, 171, 84)),
                self.tile("block/grass_block_side", block=True, overlay="block/grass_block_side_overlay"),
            )
        tint = None
        if name.endswith("_leaves") and name not in {"azalea_leaves", "flowering_azalea_leaves", "cherry_leaves", "pale_oak_leaves"}:
            tint = (104, 154, 77)
        elif name in {"short_grass", "tall_grass", "fern", "large_fern", "vine"}:
            tint = (126, 171, 84)
        top = self.tile(face("up", ("top", "end", "all", "side", "particle", "cross")), block=True, tint=tint)
        side = self.tile(face("north", ("side", "all", "particle", "front", "cross")), block=True, tint=tint)
        return top if top >= 0 else side, side if side >= 0 else top

    def item(self, name):
        tile = self.tile("item/" + name)
        if tile < 0:
            model = self.document("items/" + name).get("model", {}).get("model")
            if isinstance(model, str):
                textures, _ = self.model(model)
                tile = self.tile(textures.get("layer0"))
        return tile

    def png(self):
        rows = (len(self.images) + COLUMNS - 1) // COLUMNS
        atlas = Image.new("RGBA", (COLUMNS * TILE, rows * TILE))
        for i, image in enumerate(self.images):
            atlas.paste(image, ((i % COLUMNS) * TILE, (i // COLUMNS) * TILE))
        data = io.BytesIO()
        atlas.save(data, format="PNG", optimize=True)
        return base64.b64encode(data.getvalue()).decode("ascii")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("client_jar", type=Path)
    parser.add_argument("--folia", type=Path, help="Folia checkout for map-color fallbacks")
    args = parser.parse_args()

    block_map = (GENERATED / "block_map.js").read_text(encoding="utf-8")
    blocks = [name for _, name in json.loads(block_map.split("const BLOCK_MAP=")[1].rstrip().removesuffix(";"))]
    items = re.findall(r'"([^"]+)"', (GENERATED / "item_names.inc").read_text(encoding="utf-8"))
    map_colors = load_map_colors(args.folia) if args.folia else {}
    with ZipFile(args.client_jar) as jar:
        version = json.loads(jar.read("version.json"))
        if version.get("protocol_version") != 774:
            parser.error("use the Minecraft Java 1.21.11 client (protocol 774)")
        atlas = Atlas(jar)
        block_tiles = {}
        for name in blocks:
            top, side = atlas.block(name)
            fallback = map_colors.get(name)
            if top >= 0 or fallback:
                block_tiles[name] = [top, side, fallback]
        item_tiles = {name: tile for name in items if (tile := atlas.item(name)) >= 0}
        payload = {
            "atlas": "data:image/png;base64," + atlas.png(),
            "columns": COLUMNS,
            "tile": TILE,
            "blockSize": 8,
            "colors": atlas.colors,
            "blocks": block_tiles,
            "items": item_tiles,
        }
    script = "const DASHBOARD_MATERIALS=" + json.dumps(payload, separators=(",", ":")) + ";\n"
    GENERATED.mkdir(parents=True, exist_ok=True)
    output = GENERATED / "dashboard_materials.local.js.gz"
    output.write_bytes(gzip.compress(script.encode("utf-8"), mtime=0))
    print(f"{len(block_tiles)} blocks, {len(item_tiles)} item icons, {len(atlas.images)} tiles, "
          f"{output.stat().st_size / 1024:.0f} KiB")


if __name__ == "__main__":
    main()
