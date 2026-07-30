import fs from 'node:fs'
import net from 'node:net'
import path from 'node:path'

function argument(name, fallback) {
  const index = process.argv.indexOf(name)
  return index >= 0 && index + 1 < process.argv.length
    ? process.argv[index + 1]
    : fallback
}

const listenPort = Number(argument('--listen', '25566'))
const targetHost = argument('--target-host', '127.0.0.1')
const targetPort = Number(argument('--target', '25567'))
const outputDirectory = path.resolve(argument('--out', 'captures'))
fs.mkdirSync(outputDirectory, { recursive: true })

let nextSession = 1

function stamp() {
  return new Date().toISOString().replaceAll(':', '-').replaceAll('.', '-')
}

function writeEvent(stream, event) {
  stream.write(`${JSON.stringify({
    wallTime: new Date().toISOString(),
    monotonicNs: process.hrtime.bigint().toString(),
    ...event
  })}\n`)
}

const server = net.createServer(client => {
  const session = nextSession++
  const prefix = path.join(
    outputDirectory,
    `${stamp()}-session-${String(session).padStart(3, '0')}`
  )
  const clientToProxy = fs.createWriteStream(`${prefix}-client-to-proxy.bin`)
  const proxyToClient = fs.createWriteStream(`${prefix}-proxy-to-client.bin`)
  const events = fs.createWriteStream(`${prefix}-segments.jsonl`)
  const upstream = net.createConnection({
    host: targetHost,
    port: targetPort
  })

  let clientOffset = 0
  let proxyOffset = 0
  let closed = false

  writeEvent(events, {
    event: 'connect',
    session,
    peer: `${client.remoteAddress}:${client.remotePort}`,
    target: `${targetHost}:${targetPort}`
  })

  function close(reason, error) {
    if (closed) return
    closed = true
    writeEvent(events, {
      event: 'close',
      session,
      reason,
      error: error?.message ?? null,
      clientToProxyBytes: clientOffset,
      proxyToClientBytes: proxyOffset
    })
    client.destroy()
    upstream.destroy()
    clientToProxy.end()
    proxyToClient.end()
    events.end()
  }

  client.on('data', data => {
    const offset = clientOffset
    clientOffset += data.length
    clientToProxy.write(data)
    writeEvent(events, {
      event: 'segment',
      session,
      direction: 'client-to-proxy',
      offset,
      length: data.length
    })
    if (!upstream.write(data)) {
      client.pause()
      upstream.once('drain', () => client.resume())
    }
  })

  upstream.on('data', data => {
    const offset = proxyOffset
    proxyOffset += data.length
    proxyToClient.write(data)
    writeEvent(events, {
      event: 'segment',
      session,
      direction: 'proxy-to-client',
      offset,
      length: data.length
    })
    if (!client.write(data)) {
      upstream.pause()
      client.once('drain', () => upstream.resume())
    }
  })

  client.on('end', () => upstream.end())
  upstream.on('end', () => client.end())
  client.on('error', error => close('client-error', error))
  upstream.on('error', error => close('upstream-error', error))
  client.on('close', () => close('client-close'))
  upstream.on('close', () => close('upstream-close'))
})

server.on('error', error => {
  console.error(error.stack ?? error)
  process.exitCode = 1
})

server.listen(listenPort, '0.0.0.0', () => {
  console.log(JSON.stringify({
    event: 'listening',
    listen: `0.0.0.0:${listenPort}`,
    target: `${targetHost}:${targetPort}`,
    outputDirectory
  }))
})

function stop(signal) {
  console.log(JSON.stringify({ event: 'stopping', signal }))
  server.close(() => process.exit(0))
}

process.on('SIGINT', () => stop('SIGINT'))
process.on('SIGTERM', () => stop('SIGTERM'))
