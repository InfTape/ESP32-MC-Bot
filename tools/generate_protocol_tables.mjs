#!/usr/bin/env node

import fs from "node:fs";
import path from "node:path";
import process from "node:process";
import { fileURLToPath } from "node:url";

const dataDir = process.argv[2];
if (!dataDir) {
  console.error("usage: node tools/generate_protocol_tables.mjs <minecraft-data/data/pc/1.21.11>");
  process.exit(2);
}

const version = JSON.parse(fs.readFileSync(path.join(dataDir, "version.json"), "utf8"));
if (version.version !== 774 || version.minecraftVersion !== "1.21.11") {
  throw new Error(`expected Minecraft 1.21.11 protocol 774, got ${JSON.stringify(version)}`);
}

const items = JSON.parse(fs.readFileSync(path.join(dataDir, "items.json"), "utf8"));
const blocks = JSON.parse(fs.readFileSync(path.join(dataDir, "blocks.json"), "utf8"));
for (let i = 0; i < items.length; ++i) {
  if (items[i].id !== i) throw new Error(`non-contiguous item id at index ${i}`);
}
for (let i = 1; i < blocks.length; ++i) {
  if (blocks[i - 1].minStateId >= blocks[i].minStateId) {
    throw new Error(`block state ranges are not ordered at index ${i}`);
  }
}

const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const generatedDir = path.join(repoRoot, "main", "generated");
fs.mkdirSync(generatedDir, { recursive: true });
const quote = (value) => JSON.stringify(value);
const wrap = (values, perLine, indent = "    ") => {
  const lines = [];
  for (let i = 0; i < values.length; i += perLine) {
    lines.push(indent + values.slice(i, i + perLine).join(", ") + ",");
  }
  return lines.join("\n");
};

const itemNames = items.map((item) => quote(item.name));
const itemFile = `// item_names.inc ── 物品注册表 ID → 名称(协议 774 / Minecraft 1.21.11)
// 由 PrismarineJS/minecraft-data data/pc/1.21.11/items.json 生成,勿手改
// 生成器: tools/generate_protocol_tables.mjs
inline constexpr int kItemNameCount = ${items.length};
inline constexpr const char* const kItemNames[] = {
${wrap(itemNames, 6)}
};
`;

const stateStarts = blocks.map((block) => String(block.minStateId));
const blockNames = blocks.map((block) => quote(block.name));
const maxState = Math.max(...blocks.map((block) => block.maxStateId));
const blockFile = `// block_states.inc ── 方块状态 ID → 方块名(协议 774 / Minecraft 1.21.11)
// 由 PrismarineJS/minecraft-data data/pc/1.21.11/blocks.json 生成,勿手改
// 生成器: tools/generate_protocol_tables.mjs
// 区间连续:块 i 的状态范围 = [kBlockStateMin[i], kBlockStateMin[i+1])
inline constexpr int kBlockCount = ${blocks.length};
inline constexpr std::uint16_t kBlockStateMax = ${maxState};
inline constexpr std::uint16_t kBlockStateMin[] = {
${wrap(stateStarts, 16)}
};
inline constexpr const char* const kBlockNames[] = {
${wrap(blockNames, 6)}
};
`;

const blockMap = blocks.map((block) => [block.minStateId, block.name]);
const mapFile = `// block_map.js ── 方块状态区间起点 → 方块名(协议 774,由 blocks.json 生成,勿手改)
// 生成器: tools/generate_protocol_tables.mjs
// 区间连续:BLOCK_MAP[i] 覆盖 [min_i, min_{i+1})
const BLOCK_MAP=${JSON.stringify(blockMap)};
`;

fs.writeFileSync(path.join(generatedDir, "item_names.inc"), itemFile);
fs.writeFileSync(path.join(generatedDir, "block_states.inc"), blockFile);
fs.writeFileSync(path.join(generatedDir, "block_map.js"), mapFile);
console.log(`generated ${items.length} items, ${blocks.length} blocks, max state ${maxState}`);
