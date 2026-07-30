import { createRequire } from 'node:module'

const require = createRequire(import.meta.url)
const moduleRoot = process.env.MINECRAFT_PROTOCOL_ROOT ??
  'minecraft-protocol'
const minecraftProtocol = require(moduleRoot)

const client = minecraftProtocol.createClient({
  host: process.env.TAKEOVER_HOST ?? '127.0.0.1',
  port: Number(process.env.TAKEOVER_PORT ?? '25566'),
  username: process.env.TAKEOVER_USERNAME ?? 'burst_replay',
  version: '1.21.11',
  auth: 'offline'
})

const localTeleportId = 0x3fffffff
let pose = null
let replayStarted = false
let movementTimer = null
let stopTimer = null

function log(event, details = {}) {
  console.log(JSON.stringify({
    time: new Date().toISOString(),
    event,
    ...details
  }))
}

client.on('state', state => log('state', { state }))

client.on('chunk_batch_finished', packet => {
  client.write('chunk_batch_received', {
    chunksPerTick: Math.max(1, packet.batchSize)
  })
})

client.on('position', packet => {
  pose = {
    x: packet.x,
    y: packet.y,
    z: packet.z,
    yaw: packet.yaw,
    pitch: packet.pitch
  }
  client.write('teleport_confirm', { teleportId: packet.teleportId })

  if (packet.teleportId !== localTeleportId || replayStarted) {
    log('upstream_teleport_confirmed', { teleportId: packet.teleportId })
    return
  }

  replayStarted = true
  log('local_teleport_confirmed', { pose })

  // Reproduce the exact vanilla-client catch-up pattern found in the packet
  // capture: a false-ground movement packet followed by an immediate TickEnd
  // burst. The proxy should consume all of it while takeover is stabilizing.
  client.write('position_look', { ...pose, flags: 0 })
  for (let index = 0; index < 10; index++) {
    client.write('tick_end', {})
  }
  client.write('player_loaded', {})
  log('startup_burst_sent', { tickEnds: 10, onGround: false })

  movementTimer = setInterval(() => {
    if (!pose) return
    client.write('position_look', { ...pose, flags: 1 })
    client.write('tick_end', {})
  }, 50)

  stopTimer = setTimeout(() => {
    log('validation_complete')
    clearInterval(movementTimer)
    client.end('validation complete')
  }, 5000)
})

client.on('error', error => {
  log('error', { message: error.message, stack: error.stack })
  process.exitCode = 1
})

client.on('end', reason => {
  if (movementTimer) clearInterval(movementTimer)
  if (stopTimer) clearTimeout(stopTimer)
  log('end', { reason })
})
