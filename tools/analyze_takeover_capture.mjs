import fs from 'node:fs'
import path from 'node:path'
import zlib from 'node:zlib'
import { createRequire } from 'node:module'

const require = createRequire(import.meta.url)
const minecraftDataRoot = process.env.MINECRAFT_DATA_ROOT ?? 'minecraft-data'
const minecraftData = require(minecraftDataRoot)('1.21.11')

const segmentsPath = path.resolve(process.argv[2] ?? '')
if (!segmentsPath.endsWith('-segments.jsonl')) {
  throw new Error('usage: node tools/analyze_takeover_capture.mjs <session-segments.jsonl>')
}
const prefix = segmentsPath.slice(0, -'-segments.jsonl'.length)

function readVarInt(buffer, start = 0) {
  let result = 0
  for (let index = 0; index < 5; index++) {
    if (start + index >= buffer.length) throw new Error('truncated VarInt')
    const byte = buffer[start + index]
    result |= (byte & 0x7f) << (7 * index)
    if ((byte & 0x80) === 0) {
      return { value: result | 0, bytes: index + 1 }
    }
  }
  throw new Error('oversized VarInt')
}

function frameStream(buffer, direction, segments) {
  const frames = []
  let offset = 0
  let segmentIndex = 0
  while (offset < buffer.length) {
    const length = readVarInt(buffer, offset)
    const frameStart = offset + length.bytes
    const frameEnd = frameStart + length.value
    if (length.value < 0 || frameEnd > buffer.length) {
      throw new Error(`${direction}: invalid frame at ${offset}`)
    }
    while (
      segmentIndex + 1 < segments.length &&
      segments[segmentIndex].offset + segments[segmentIndex].length < frameEnd
    ) {
      segmentIndex++
    }
    const segment = segments[segmentIndex]
    frames.push({
      direction,
      streamOffset: offset,
      wireLength: frameEnd - offset,
      frame: buffer.subarray(frameStart, frameEnd),
      wallTime: segment.wallTime,
      monotonicNs: BigInt(segment.monotonicNs),
      segmentOffset: segment.offset,
      segmentLength: segment.length
    })
    offset = frameEnd
  }
  return frames
}

function packetName(state, direction, packetId) {
  const side = direction === 'client-to-proxy' ? 'toServer' : 'toClient'
  const mappings =
    minecraftData.protocol[state]?.[side]?.types?.packet?.[1]?.[0]?.type?.[1]
      ?.mappings
  const key = `0x${packetId.toString(16).padStart(2, '0')}`
  return mappings?.[key] ?? `unknown_${key}`
}

function decodeFrame(frame, compressionThreshold) {
  let packet = frame
  let compressed = false
  if (compressionThreshold >= 0) {
    const dataLength = readVarInt(frame)
    if (dataLength.value === 0) {
      packet = frame.subarray(dataLength.bytes)
    } else {
      packet = zlib.inflateSync(frame.subarray(dataLength.bytes))
      compressed = true
      if (packet.length !== dataLength.value) {
        throw new Error(
          `inflate length ${packet.length} != ${dataLength.value}`
        )
      }
    }
  }
  const id = readVarInt(packet)
  return {
    packetId: id.value,
    payload: packet.subarray(id.bytes),
    packetLength: packet.length,
    compressed
  }
}

function details(name, payload) {
  try {
    if (name === 'teleport_confirm') {
      return { teleportId: readVarInt(payload).value }
    }
    if (name === 'position' && payload.length > 40) {
      const teleport = readVarInt(payload)
      const offset = teleport.bytes
      return {
        teleportId: teleport.value,
        x: payload.readDoubleBE(offset),
        y: payload.readDoubleBE(offset + 8),
        z: payload.readDoubleBE(offset + 16),
        yaw: payload.readFloatBE(offset + 48),
        pitch: payload.readFloatBE(offset + 52),
        relativeFlags: payload.readUInt32BE(offset + 56)
      }
    }
    if (name === 'position' || name === 'position_look') {
      const value = {
        x: payload.readDoubleBE(0),
        y: payload.readDoubleBE(8),
        z: payload.readDoubleBE(16)
      }
      if (name === 'position_look') {
        value.yaw = payload.readFloatBE(24)
        value.pitch = payload.readFloatBE(28)
        value.flags = payload[32]
      } else {
        value.flags = payload[24]
      }
      return value
    }
    if (name === 'look') {
      return {
        yaw: payload.readFloatBE(0),
        pitch: payload.readFloatBE(4),
        flags: payload[8]
      }
    }
    if (name === 'flying') return { flags: payload[0] }
    if (name === 'player_input') return { inputs: payload[0] }
    if (name === 'update_view_position') {
      const x = readVarInt(payload)
      return {
        chunkX: x.value,
        chunkZ: readVarInt(payload, x.bytes).value
      }
    }
    if (name === 'chunk_batch_finished') {
      return { batchSize: readVarInt(payload).value }
    }
    if (name === 'map_chunk') {
      return {
        chunkX: payload.readInt32BE(0),
        chunkZ: payload.readInt32BE(4),
        payloadBytes: payload.length
      }
    }
  } catch (error) {
    return { decodeError: error.message }
  }
  return undefined
}

const segmentLines = fs
  .readFileSync(segmentsPath, 'utf8')
  .trim()
  .split(/\r?\n/)
  .filter(Boolean)
  .map(line => JSON.parse(line))
const segmentByDirection = {
  'client-to-proxy': segmentLines.filter(
    event => event.event === 'segment' && event.direction === 'client-to-proxy'
  ),
  'proxy-to-client': segmentLines.filter(
    event => event.event === 'segment' && event.direction === 'proxy-to-client'
  )
}
const frames = [
  ...frameStream(
    fs.readFileSync(`${prefix}-client-to-proxy.bin`),
    'client-to-proxy',
    segmentByDirection['client-to-proxy']
  ),
  ...frameStream(
    fs.readFileSync(`${prefix}-proxy-to-client.bin`),
    'proxy-to-client',
    segmentByDirection['proxy-to-client']
  )
].sort((left, right) =>
  left.monotonicNs < right.monotonicNs
    ? -1
    : left.monotonicNs > right.monotonicNs
      ? 1
      : left.direction.localeCompare(right.direction)
)

let state = 'handshaking'
let compressionThreshold = -1
const packets = []
for (const frame of frames) {
  const decoded = decodeFrame(frame.frame, compressionThreshold)
  const name = packetName(state, frame.direction, decoded.packetId)
  const packet = {
    index: packets.length,
    wallTime: frame.wallTime,
    monotonicNs: frame.monotonicNs.toString(),
    direction: frame.direction,
    state,
    packetId: decoded.packetId,
    name,
    wireLength: frame.wireLength,
    packetLength: decoded.packetLength,
    compressed: decoded.compressed,
    segmentOffset: frame.segmentOffset,
    segmentLength: frame.segmentLength,
    details: details(name, decoded.payload)
  }
  packets.push(packet)

  if (
    state === 'handshaking' &&
    frame.direction === 'client-to-proxy' &&
    decoded.packetId === 0
  ) {
    let offset = readVarInt(decoded.payload).bytes
    const hostLength = readVarInt(decoded.payload, offset)
    offset += hostLength.bytes + hostLength.value + 2
    const nextState = readVarInt(decoded.payload, offset).value
    state = nextState === 1 ? 'status' : 'login'
  } else if (
    state === 'login' &&
    frame.direction === 'proxy-to-client' &&
    decoded.packetId === 3
  ) {
    compressionThreshold = readVarInt(decoded.payload).value
    packet.details = { compressionThreshold }
  } else if (
    state === 'login' &&
    frame.direction === 'client-to-proxy' &&
    decoded.packetId === 3
  ) {
    state = 'configuration'
  } else if (
    state === 'configuration' &&
    frame.direction === 'client-to-proxy' &&
    decoded.packetId === 3
  ) {
    state = 'play'
  }
}

const timelinePath = `${prefix}-packets.jsonl`
fs.writeFileSync(
  timelinePath,
  `${packets.map(packet => JSON.stringify(packet)).join('\n')}\n`
)

const playServerbound = packets.filter(
  packet => packet.state === 'play' && packet.direction === 'client-to-proxy'
)
const counts = Object.fromEntries(
  [...new Set(playServerbound.map(packet => packet.name))]
    .sort()
    .map(name => [
      name,
      playServerbound.filter(packet => packet.name === name).length
    ])
)
const tickEnds = playServerbound.filter(packet => packet.name === 'tick_end')
const tickDeltasMs = tickEnds.slice(1).map((packet, index) =>
  Number(
    (BigInt(packet.monotonicNs) - BigInt(tickEnds[index].monotonicNs)) /
      1000000n
  )
)
const deltaBuckets = {
  under20: tickDeltasMs.filter(value => value < 20).length,
  under35: tickDeltasMs.filter(value => value >= 20 && value < 35).length,
  normal35To70: tickDeltasMs.filter(value => value >= 35 && value <= 70).length,
  over70: tickDeltasMs.filter(value => value > 70).length
}
const anomalies = tickEnds
  .slice(1)
  .map((packet, index) => ({
    index: packet.index,
    wallTime: packet.wallTime,
    deltaMs: tickDeltasMs[index],
    previous: playServerbound
      .filter(item => item.index <= packet.index)
      .slice(-5)
      .map(item => item.name)
  }))
  .filter(item => item.deltaMs < 35 || item.deltaMs > 70)

console.log(
  JSON.stringify(
    {
      input: segmentsPath,
      timeline: timelinePath,
      compressionThreshold,
      totalPackets: packets.length,
      playServerboundCounts: counts,
      tickEnds: tickEnds.length,
      tickDeltaMs: {
        min: tickDeltasMs.length ? Math.min(...tickDeltasMs) : null,
        max: tickDeltasMs.length ? Math.max(...tickDeltasMs) : null,
        average: tickDeltasMs.length
          ? tickDeltasMs.reduce((sum, value) => sum + value, 0) /
            tickDeltasMs.length
          : null,
        buckets: deltaBuckets
      },
      anomalies: anomalies.slice(0, 100),
      clientboundPositions: packets
        .filter(
          packet =>
            packet.state === 'play' &&
            packet.direction === 'proxy-to-client' &&
            packet.name === 'position'
        )
        .map(packet => ({
          index: packet.index,
          wallTime: packet.wallTime,
          details: packet.details
        }))
        .slice(0, 100)
    },
    null,
    2
  )
)
