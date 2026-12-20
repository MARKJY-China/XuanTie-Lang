#!/usr/bin/env node
// tools/check-lsp-issue203.mjs —— issue #203 的 LSP 回归:
//   1) ruo 关键字补全中 若 排在 弱 前;
//   2) 显式返回类型 函 f(): 数组 的 函数(). 成员补全;
//   3) 未注解包装函数 返 外函() 的数组返回类型推断;
//   4) 函数返回类型给变量推断(设 d = f(); d. 补字典成员)。
// 真启动 LSP 进程走 stdio JSON-RPC,不依赖 IDE 窗口。
//
// 用法: node tools/check-lsp-issue203.mjs
import { spawn } from 'node:child_process'
import { existsSync, mkdtempSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { dirname, join } from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'

const ROOT = join(dirname(fileURLToPath(import.meta.url)), '..')
const LSP = join(ROOT, 'build', 'xt_lsp.exe')
const XTC = join(ROOT, 'build', 'xtc_s4.exe')
const fixture = mkdtempSync(join(tmpdir(), 'xt-lsp-203-'))
const file = join(fixture, '主.xt')
const uri = pathToFileURL(file).href
let pass = 0
let fail = 0

function check(name, ok, detail = '') {
  if (ok) {
    pass++
    console.log(`PASS: ${name}${detail ? ` (${detail})` : ''}`)
  } else {
    fail++
    console.error(`FAIL: ${name}${detail ? ` (${detail})` : ''}`)
  }
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms))
}

function makeClient() {
  const child = spawn(LSP, [], { stdio: ['pipe', 'pipe', 'ignore'] })
  let buf = Buffer.alloc(0)
  const pending = new Map()
  let nextId = 1

  child.stdout.on('data', (chunk) => {
    buf = Buffer.concat([buf, chunk])
    for (;;) {
      const headEnd = buf.indexOf('\r\n\r\n')
      if (headEnd < 0) return
      const m = /Content-Length:\s*(\d+)/i.exec(buf.subarray(0, headEnd).toString('ascii'))
      if (!m) {
        buf = buf.subarray(headEnd + 4)
        continue
      }
      const bodyStart = headEnd + 4
      const len = Number(m[1])
      if (buf.length < bodyStart + len) return
      const body = buf.subarray(bodyStart, bodyStart + len).toString('utf8')
      buf = buf.subarray(bodyStart + len)
      let msg
      try {
        msg = JSON.parse(body)
      } catch {
        continue
      }
      if (msg.id != null && pending.has(msg.id)) {
        const p = pending.get(msg.id)
        pending.delete(msg.id)
        clearTimeout(p.timer)
        p.resolve(msg)
      }
    }
  })

  function send(obj) {
    const body = JSON.stringify(obj)
    child.stdin.write(`Content-Length: ${Buffer.byteLength(body)}\r\n\r\n${body}`)
  }

  function request(method, params) {
    const id = nextId++
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        pending.delete(id)
        reject(new Error(`请求超时: ${method}`))
      }, 10000)
      pending.set(id, { resolve, reject, timer })
      send({ jsonrpc: '2.0', id, method, params })
    })
  }

  return { child, send, request }
}

async function completion(text, line, character) {
  const c = makeClient()
  try {
    await c.request('initialize', {
      processId: process.pid,
      rootUri: pathToFileURL(fixture).href,
      capabilities: {},
      _xtcPath: XTC,
    })
    c.send({ jsonrpc: '2.0', method: 'initialized', params: {} })
    c.send({
      jsonrpc: '2.0',
      method: 'textDocument/didOpen',
      params: {
        textDocument: { uri, languageId: 'xuantie', version: 1, text },
        _fsPath: file,
      },
    })
    await sleep(700)
    const res = await c.request('textDocument/completion', {
      textDocument: { uri },
      position: { line, character },
    })
    return Array.isArray(res.result) ? res.result : []
  } finally {
    try {
      c.send({ jsonrpc: '2.0', id: 9999, method: 'shutdown', params: null })
      c.send({ jsonrpc: '2.0', method: 'exit', params: {} })
    } catch {
      // ignore
    }
    setTimeout(() => c.child.kill(), 100)
  }
}

async function main() {
  if (!existsSync(LSP)) {
    console.error(`缺少 LSP 二进制: ${LSP}`)
    process.exit(1)
  }
  try {
    {
      const items = await completion('ruo', 0, 3)
      const ruo = items.find((x) => x.label === '若')
      const weak = items.find((x) => x.label === '弱')
      check('ruo 补全包含 若/弱', !!ruo && !!weak)
      check('ruo 排序 若 优先于 弱', !!ruo && !!weak && String(ruo.sortText) < String(weak.sortText), `若=${ruo?.sortText} 弱=${weak?.sortText}`)
    }
    {
      const items = await completion('zhen', 0, 4)
      const truth = items.find((x) => x.label === '真')
      const integerType = items.find((x) => x.label === '整')
      check('zhen 补全包含 真/整', !!truth && !!integerType)
      check('zhen 排序 真 优先于 整', !!truth && !!integerType && String(truth.sortText) < String(integerType.sortText), `真=${truth?.sortText} 整=${integerType?.sortText}`)
    }
    {
      const text = ['函 取列表(): 数组 {', '    返 [1, 2, 3]', '}', '取列表().'].join('\n')
      const items = await completion(text, 3, '取列表().'.length)
      const labels = new Set(items.map((x) => x.label))
      check('显式返回 数组 的 函数(). 补 长度', labels.has('长度'), [...labels].join(','))
      check('显式返回 数组 的 函数(). 补 追加', labels.has('追加'))
      check('函数(). 不混关键字', !labels.has('若'))
    }
    {
      const text = ['外 函 xt_get_args(): 数组', '函 获取参数() {', '    返 xt_get_args()', '}', '获取参数().'].join('\n')
      const items = await completion(text, 4, '获取参数().'.length)
      const labels = new Set(items.map((x) => x.label))
      check('包装外函推断 数组 + 函数(). 补 长度', labels.has('长度'), [...labels].join(','))
      check('包装外函推断 数组 + 函数(). 补 连接', labels.has('连接'))
    }
    {
      const text = ['函 取字典(): 字典 {', '    返 {"a": 1}', '}', '设 d = 取字典()', 'd.'].join('\n')
      const items = await completion(text, 4, 2)
      const labels = new Set(items.map((x) => x.label))
      check('函数返回 字典 → 变量补 获取', labels.has('获取'), [...labels].join(','))
      check('函数返回 字典 → 变量补 键集', labels.has('键集'))
    }
    console.log(`\n== LSP issue #203: ${pass} passed, ${fail} failed ==`)
  } finally {
    rmSync(fixture, { recursive: true, force: true })
  }
  process.exit(fail === 0 ? 0 : 1)
}

await main()
