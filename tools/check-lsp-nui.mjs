#!/usr/bin/env node
// tools/check-lsp-nui.mjs —— LSP NUI 补全/诊断回归(无窗口):
//   1) NUI. 与已输入部分成员 NUI.导 都走模块成员补全,包含 导入字体,insertText 不带 NUI. 前缀;
//   2) 光标前没有 NUI. 时裸输库成员(如 加载),insertText 才补全 NUI. 前缀;
//   3) 相对路径引 NUI、内置命名空间 文件.存、变量方法 x.截 同样识别已输入片段;
//   4) 未引 NUI 时 NUI. 不误补(保持原行为);
//   5) NUI API 调用缺参数/少参数时 didOpen 实时报错误诊断,参数正确不误报;
//   6) .nui 绑定补全:窗口变量(xt 变量名) → 界面名 → 组件 id → 信号名 四段式;
//      LSP 对不存在的界面/组件/不支持的信号/未绑定窗口变量/非四段式带点函名实时报错;
//   7) API 选项字典补全:切换界面/加载界面带选项/切换窗口/返回界面 的键与值
//      (界面名取当前绑定或目标 .nui 的 interfaces;界面序号/动画/布尔/数字;接受后触发下一轮补全)。
// 真启动 LSP 进程走 stdio JSON-RPC,不依赖 IDE 窗口。
//
// 用法: node tools/check-lsp-nui.mjs
import { spawn } from 'node:child_process'
import { copyFileSync, existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { dirname, join } from 'node:path'
import { fileURLToPath, pathToFileURL } from 'node:url'

const ROOT = join(dirname(fileURLToPath(import.meta.url)), '..')
const LSP = join(ROOT, 'build', 'xt_lsp.exe')
const XTC = join(ROOT, 'build', 'dist', 'xtc.exe')
const fixture = mkdtempSync(join(tmpdir(), 'xt-lsp-nui-'))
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

const sleep = (ms) => new Promise((r) => setTimeout(r, ms))

function makeClient() {
  const child = spawn(LSP, [], { stdio: ['pipe', 'pipe', 'ignore'] })
  let buf = Buffer.alloc(0)
  const pending = new Map()
  const notes = []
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
      } else if (msg.method === 'textDocument/publishDiagnostics') {
        notes.push(msg.params)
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
      }, 20000)
      pending.set(id, { resolve, reject, timer })
      send({ jsonrpc: '2.0', id, method, params })
    })
  }

  return { child, send, request, notes }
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
    await sleep(900)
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
    setTimeout(() => c.child.kill(), 150)
  }
}

/** 用 <|> 标出光标位置,自动算出 LSP 行列后请求补全 */
async function completionAt(marked) {
  const marker = '<|>'
  const idx = marked.indexOf(marker)
  if (idx < 0) throw new Error('completionAt 缺少光标标记 <|>')
  const text = marked.slice(0, idx) + marked.slice(idx + marker.length)
  const before = marked.slice(0, idx)
  const lines = before.split('\n')
  return completion(text, lines.length - 1, lines[lines.length - 1].length)
}

async function diagnostics(text) {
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
    await sleep(900)
    const last = c.notes.length > 0 ? c.notes[c.notes.length - 1] : null
    return last && Array.isArray(last.diagnostics) ? last.diagnostics : []
  } finally {
    try {
      c.send({ jsonrpc: '2.0', id: 9999, method: 'shutdown', params: null })
      c.send({ jsonrpc: '2.0', method: 'exit', params: {} })
    } catch {
      // ignore
    }
    setTimeout(() => c.child.kill(), 150)
  }
}

async function main() {
  if (!existsSync(LSP)) {
    console.error(`缺少 LSP 二进制: ${LSP}`)
    process.exit(1)
  }
  writeFileSync(file, '')
  // 复制一份 NUI.xt 到夹具内,覆盖「相对路径引 NUI」而不依赖仓库目录层级
  mkdirSync(join(fixture, 'lib', 'NUI'), { recursive: true })
  copyFileSync(join(ROOT, 'lib', 'NUI', 'NUI.xt'), join(fixture, 'lib', 'NUI', 'NUI.xt'))
  // 新格式 .nui 窗口夹具:窗口级 width/height + interfaces 界面数组
  writeFileSync(join(fixture, '界面.nui'), JSON.stringify({
    name: '测试窗口',
    title: '测试',
    width: 320,
    height: 200,
    interfaces: [
      {
        name: '主界面',
        title: '主',
        components: [
          { id: '按钮1', type: '按钮', layout: { x: 10, y: 10, w: 80, h: 40 }, props: {}, children: [] },
          { id: '标题1', type: '文本', layout: { x: 10, y: 60, w: 80, h: 20 }, props: {}, children: [] },
          { id: '编辑框1', type: '编辑框', layout: { x: 10, y: 90, w: 120, h: 40 }, props: {}, children: [] },
        ],
      },
      {
        name: '设置界面',
        title: '设置',
        components: [
          { id: '按钮2', type: '按钮', layout: { x: 10, y: 10, w: 80, h: 40 }, props: {}, children: [] },
          { id: '标题2', type: '文本', layout: { x: 10, y: 60, w: 80, h: 20 }, props: {}, children: [] },
        ],
      },
    ],
  }))
  // 旧单窗口格式夹具:兼容解析为同名单界面
  writeFileSync(join(fixture, '旧窗口.nui'), JSON.stringify({
    name: '旧窗口',
    title: '旧',
    width: 300,
    height: 180,
    components: [
      { id: '按钮1', type: '按钮', layout: { x: 10, y: 10, w: 80, h: 40 }, props: {}, children: [] },
    ],
  }))
  const nuiHead = '引 "NUI" 予 NUI\n设 窗口A = NUI.加载界面带选项("界面.nui", {"界面名": "主界面"})\n'
  const legacyHead = '引 "NUI" 予 NUI\n设 旧 = NUI.加载界面("旧窗口.nui")\n'
  try {
    {
      const items = await completion('引 "NUI" 予 NUI\nNUI.', 1, 4)
      const it = items.find((x) => x.label === '导入字体')
      check('NUI. 含 导入字体 补全', !!it, `${items.length} 项`)
      check('NUI. 的 导入字体 insertText 不带 NUI. 前缀', !!it && it.insertText === '导入字体($0)', it?.insertText ?? '无')
      check('NUI. 只返回模块成员(不混关键字)', items.length > 0 && items.every((x) => x.detail === 'NUI 模块成员'), `${items.length} 项`)
    }
    {
      const items = await completion('引 "NUI" 予 NUI\nNUI.导', 1, 5)
      const it = items.find((x) => x.label === '导入字体')
      check('NUI.导 含 导入字体 补全', !!it, `${items.length} 项`)
      check('NUI.导 的 导入字体 insertText 不带 NUI. 前缀', !!it && it.insertText === '导入字体($0)', it?.insertText ?? '无')
      check('NUI.导 只返回模块成员(不混关键字)', items.length > 0 && items.every((x) => x.detail === 'NUI 模块成员'), `${items.length} 项`)
    }
    {
      const items = await completion('引 "NUI" 予 NUI\nNUI.加', 1, 5)
      const it = items.find((x) => x.label === '加载界面')
      check('NUI.加 含 加载界面 补全且不带前缀', !!it && it.insertText === '加载界面($0)', it?.insertText ?? '无')
    }
    {
      const items = await completion('引 "NUI" 予 NUI\n加载', 1, 2)
      const it = items.find((x) => x.label === '加载界面')
      check('无 NUI. 前缀时裸输 加载界面 补全带 NUI. 前缀', !!it && it.insertText === 'NUI.加载界面($0)', it?.insertText ?? '无')
    }
    {
      const items = await completion('引 "lib/NUI/NUI.xt" 予 NUI\nNUI.导', 1, 5)
      const it = items.find((x) => x.label === '导入字体')
      check('相对路径引 NUI 时 NUI.导 同样补 导入字体', !!it && it.insertText === '导入字体($0)', it?.insertText ?? '无')
    }
    {
      const items = await completion('引 "NUI" 予 NUI\n文件.存', 1, 4)
      const it = items.find((x) => x.label === '存在?')
      check('内置命名空间 文件.存 识别已输入片段', !!it && it.insertText === '存在?($0)', it?.insertText ?? `无(${items.length} 项)`)
    }
    {
      const items = await completion('设 x = "abc"\nx.截', 1, 3)
      const it = items.find((x) => x.label === '截取')
      check('变量方法 x.截 识别已输入片段', !!it && it.insertText === '截取($0)', it?.insertText ?? `无(${items.length} 项)`)
    }
    {
      const items = await completion('NUI.', 0, 4)
      check('未引 NUI 时 NUI. 不误补', items.length === 0, `${items.length} 项`)
    }
    {
      const diags = await diagnostics('引 "NUI" 予 NUI\nNUI.导入字体()\n')
      check(
        'NUI.导入字体() 缺参实时报错误诊断',
        diags.some((d) => d.severity === 1 && d.message === "函数 'NUI.导入字体' 声明需要 1 个参数,但调用给了 0 个"),
        diags.map((d) => d.message).join(' | '),
      )
    }
    {
      const diags = await diagnostics('引 "NUI" 予 NUI\nNUI.加载界面带选项("./界面.nui")\n')
      check(
        'NUI.加载界面带选项 少第二参实时报错',
        diags.some((d) => d.severity === 1 && d.message === "函数 'NUI.加载界面带选项' 声明需要 2 个参数,但调用给了 1 个"),
        diags.map((d) => d.message).join(' | '),
      )
    }
    {
      const diags = await diagnostics('引 "NUI" 予 NUI\nNUI.导入字体("./界面.nui")\n')
      check('API 参数个数正确不报参数错误', !diags.some((d) => d.message.includes('声明需要')), diags.map((d) => d.message).join(' | '))
    }
    // ---------- 四段式信号补全:窗口变量 → 界面名 → 组件 id → 信号名 ----------
    {
      const prefix = '函 窗口A'
      const items = await completion(`${nuiHead}${prefix}`, 2, prefix.length)
      const win = items.find((x) => x.label === '窗口A')
      check('函 窗口变量 补全窗口变量并自动触发界面补全', !!win && win.command?.command === 'editor.action.triggerSuggest', JSON.stringify(win?.command))
    }
    {
      const prefix = '函 窗口A.'
      const items = await completion(`${nuiHead}${prefix}`, 2, prefix.length)
      const main = items.find((x) => x.label === '主界面')
      const settings = items.find((x) => x.label === '设置界面')
      check('函 窗口变量. 补全界面名', !!main && !!settings, `${items.length} 项`)
      check('界面名补全 insertText 追加点号并自动触发组件补全', main?.insertText === '主界面.' && settings?.insertText === '设置界面.' && main?.command?.command === 'editor.action.triggerSuggest', JSON.stringify([main?.insertText, main?.command?.command]))
    }
    {
      const prefix = '函 窗口A.主界面.'
      const items = await completion(`${nuiHead}${prefix}`, 2, prefix.length)
      const button = items.find((x) => x.label === '按钮1')
      const title = items.find((x) => x.label === '标题1')
      check('函 窗口变量.界面名. 补全组件 id', !!button && !!title && !!items.find((x) => x.label === '编辑框1'), `${items.length} 项`)
      check('组件补全不混信号名', !items.some((x) => x.label === '被单击'))
      check('有信号组件补全 insertText 追加点号并自动触发信号补全', button?.insertText === '按钮1.' && button?.command?.command === 'editor.action.triggerSuggest', JSON.stringify([button?.insertText, button?.command?.command]))
      check('无信号组件补全 insertText 不追加点号', title?.insertText === '标题1', title?.insertText ?? '无')
      check('不混另一界面的组件', !items.some((x) => x.label === '按钮2'))
    }
    {
      const prefix = '函 窗口A.设置界面.'
      const items = await completion(`${nuiHead}${prefix}`, 2, prefix.length)
      check('按界面限定组件(F 界面2 只出按钮2/标题2)', !!items.find((x) => x.label === '按钮2') && !items.some((x) => x.label === '按钮1'), `${items.length} 项`)
    }
    {
      const prefix = '函 窗口A.主界面.按钮1.'
      const items = await completion(`${nuiHead}${prefix}`, 2, prefix.length)
      const sig = items.find((x) => x.label === '被单击')
      check('函 窗口变量.界面名.组件id. 补全信号名', !!sig, `${items.length} 项`)
      check('按钮信号补全不混其他信号', !items.some((x) => x.label === '内容改变'))
      check('被单击补全为无参片段', !!sig && sig.insertText === '被单击($0)' && sig.insertTextFormat === 2, JSON.stringify(sig))
    }
    {
      const prefix = '函 窗口A.主界面.编辑框1.'
      const items = await completion(`${nuiHead}${prefix}`, 2, prefix.length)
      const sig = items.find((x) => x.label === '内容改变')
      check('编辑框信号补全为 内容改变(新内容)', !!sig && sig.insertText === '内容改变(新内容)', JSON.stringify(sig))
    }
    {
      const prefix = '函 窗口A.设置界面.按钮2.'
      const items = await completion(`${nuiHead}${prefix}`, 2, prefix.length)
      const sig = items.find((x) => x.label === '被单击')
      check('第二界面组件同样补全信号', !!sig && sig.detail.includes('窗口A.设置界面.按钮2'), JSON.stringify(sig))
    }
    {
      const prefix = '函 旧.旧窗口.按钮1.'
      const items = await completion(`${legacyHead}${prefix}`, 2, prefix.length)
      const sig = items.find((x) => x.label === '被单击')
      check('旧单窗口 .nui 兼容绑定四段式补全', !!sig, `${items.length} 项`)
    }
    // ---------- 信号处理函不应出现在普通代码补全(不能当调用函数补出) ----------
    {
      const doc = `${nuiHead}函 窗口A.主界面.按钮1.被单击() {\n    \n}\n`
      const items = await completion(doc, 3, 4)
      check('普通代码补全不出现信号处理函(带点函名)', items.length > 0 && !items.some((x) => String(x.label).includes('.')), items.map((x) => x.label).filter((l) => l.includes('.')).join(',') || `${items.length} 项`)
    }
    // ---------- 四段式信号诊断 ----------
    {
      const diags = await diagnostics(`${nuiHead}函 窗口A.主界面.按钮1.被单击() {\n}\n`)
      check('合法四段式信号处理函不报信号诊断', !diags.some((d) => d.message.includes('信号处理函')), diags.map((d) => d.message).join(' | '))
    }
    {
      const diags = await diagnostics(`${legacyHead}函 旧.旧窗口.按钮1.被单击() {\n}\n`)
      check('旧单窗口兼容绑定合法四段式不报信号诊断', !diags.some((d) => d.message.includes('信号处理函')), diags.map((d) => d.message).join(' | '))
    }
    {
      const diags = await diagnostics(`${nuiHead}函 窗口A.主界面.不存在.被单击() {\n}\n`)
      const hit = diags.find((d) => d.severity === 1 && d.message.includes("不存在的组件 '不存在'"))
      check('不存在的组件 id 实时报错误诊断', !!hit, diags.map((d) => d.message).join(' | '))
    }
    {
      const diags = await diagnostics(`${nuiHead}函 窗口A.主界面.按钮1.内容改变(新内容) {\n}\n`)
      const hit = diags.find((d) => d.severity === 1 && d.message.includes("不支持信号 '内容改变'"))
      check('组件不支持的信号实时报错误诊断', !!hit && hit.message.includes('可用信号：被单击'), diags.map((d) => d.message).join(' | '))
    }
    {
      const diags = await diagnostics(`${nuiHead}函 窗口A.主界面.标题1.被单击() {\n}\n`)
      const hit = diags.find((d) => d.severity === 1 && d.message.includes("组件 '标题1'（文本）没有可用的信号处理函"))
      check('无信号组件绑定信号实时报错误诊断', !!hit, diags.map((d) => d.message).join(' | '))
    }
    {
      const diags = await diagnostics(`${nuiHead}函 不存在窗口.主界面.按钮1.被单击() {\n}\n`)
      const hit = diags.find((d) => d.severity === 1 && d.message.includes("未绑定的窗口变量 '不存在窗口'"))
      check('未绑定的窗口变量实时报错误诊断', !!hit, diags.map((d) => d.message).join(' | '))
    }
    {
      const diags = await diagnostics(`${nuiHead}函 窗口A.不存在界面.按钮1.被单击() {\n}\n`)
      const hit = diags.find((d) => d.severity === 1 && d.message.includes("不存在的界面 '不存在界面'"))
      check('不存在的界面名实时报错误诊断', !!hit, diags.map((d) => d.message).join(' | '))
    }
    {
      const diags = await diagnostics(`${nuiHead}函 窗口A.主界面.按钮1() {\n}\n`)
      const hit = diags.find((d) => d.severity === 1 && d.message.includes('四段式'))
      check('非 窗口变量.界面.组件id.信号名 四段式带点函名实时报错', !!hit, diags.map((d) => d.message).join(' | '))
    }
    {
      const diags = await diagnostics(`${nuiHead}函 窗口A.按钮1.被单击() {\n}\n`)
      const hit = diags.find((d) => d.severity === 1 && d.message.includes('四段式'))
      check('旧三段式信号函名实时报四段式错误', !!hit, diags.map((d) => d.message).join(' | '))
    }
    {
      const diags = await diagnostics('函 窗口A.主界面.不存在.被单击() {\n}\n')
      check('文档未绑定 .nui 时不误报信号处理函诊断', !diags.some((d) => d.message.includes('信号处理函')), diags.map((d) => d.message).join(' | '))
    }
    // ---------- API 选项字典补全 ----------
    {
      const items = await completion(`${nuiHead}NUI.切换界面("`, 2, `NUI.切换界面("`.length)
      check('切换界面 路径实参内不弹选项键补全', !items.some((x) => String(x.detail ?? '').includes('API 选项键')), `${items.length} 项`)
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换界面("", {<|>})`)
      const labels = items.map((x) => x.label)
      const name = items.find((x) => x.label === '界面名')
      const idx = items.find((x) => x.label === '界面序号')
      check(
        '切换界面 选项字典补全部键',
        ['界面名', '界面序号', '外部', '字体', '动画', '动画时长'].every((k) => labels.includes(k)) && !labels.includes('关闭旧窗口'),
        labels.join(','),
      )
      check('界面名键插入 键:"$0" 并触发继续补全',
        name?.textEdit?.newText === '"界面名":"$0"' && name?.insertTextFormat === 2 && name?.command?.command === 'editor.action.triggerSuggest',
        JSON.stringify(name?.textEdit?.newText) + ' / ' + JSON.stringify(name?.command?.command),
      )
      check('数值键插入 键:$0(不带引号)', idx?.textEdit?.newText === '"界面序号":$0', JSON.stringify(idx?.textEdit?.newText))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换界面("", {"界面名":"<|>"})`)
      const labels = items.map((x) => x.label)
      const main = items.find((x) => x.label === '主界面')
      check('切换界面(空) 界面名值补全当前绑定窗口的 interfaces', labels.includes('主界面') && labels.includes('设置界面'), labels.join(','))
      check('界面名值补全带引号+逗号并触发下一轮键补全',
        main?.textEdit?.newText === '"主界面", "$0"' && main?.command?.command === 'editor.action.triggerSuggest',
        JSON.stringify(main?.textEdit?.newText),
      )
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换界面("界面.nui", {"界面名":"<|>"})`)
      const labels = items.map((x) => x.label)
      check('切换界面(非空路径) 界面名值取目标 .nui 的 interfaces', labels.includes('主界面') && labels.includes('设置界面'), labels.join(','))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换界面("", {"界面序号":"<|>"})`)
      const labels = items.map((x) => x.label)
      const zero = items.find((x) => x.label === '0')
      check('界面序号值按界面数量补数字', labels.join(',') === '0,1', labels.join(','))
      check('数字值补全不带引号并追加上逗号空串', zero?.textEdit?.newText === '0, "$0"', JSON.stringify(zero?.textEdit?.newText))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换界面("", {"界面名":"主界面", "<|>"})`)
      const labels = items.map((x) => x.label)
      check('完成一个选项后下一轮键补全排除已用键', labels.includes('界面序号') && !labels.includes('界面名'), labels.join(','))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换界面("", {"窗口名":"<|>"})`)
      const labels = items.map((x) => x.label)
      check('兼容别名键 窗口名 也补界面名', labels.includes('主界面') && labels.includes('设置界面'), labels.join(','))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换界面("", {"窗口序号":"<|>"})`)
      const labels = items.map((x) => x.label)
      check('兼容别名键 窗口序号 也补数字', labels.join(',') === '0,1', labels.join(','))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换界面("", {"动画":"<|>"})`)
      const labels = items.map((x) => x.label)
      const none = items.find((x) => x.label === '无')
      check('切换界面 动画值补 无/渐入', labels.includes('无') && labels.includes('渐入'), labels.join(','))
      check('动画值补全带引号+逗号', none?.textEdit?.newText === '"无", "$0"', JSON.stringify(none?.textEdit?.newText))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.加载界面带选项("界面.nui", {<|>})`)
      const labels = items.map((x) => x.label)
      const win = items.find((x) => x.label === '窗口')
      check(
        '加载界面带选项 选项键补全',
        ['界面名', '界面序号', '外部', '字体', '窗口'].every((k) => labels.includes(k)) && !labels.includes('动画'),
        labels.join(','),
      )
      check('布尔键 窗口 插入 键:$0', win?.textEdit?.newText === '"窗口":$0', JSON.stringify(win?.textEdit?.newText))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.加载界面带选项("界面.nui", {"界面名":"<|>"})`)
      const labels = items.map((x) => x.label)
      check('加载界面带选项 界面名值补全', labels.includes('主界面') && labels.includes('设置界面'), labels.join(','))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换窗口("界面.nui", {<|>})`)
      const labels = items.map((x) => x.label)
      const closeOld = items.find((x) => x.label === '关闭旧窗口')
      check(
        '切换窗口 选项键补全',
        ['界面名', '界面序号', '关闭旧窗口', '窗口', '字体', '外部'].every((k) => labels.includes(k)),
        labels.join(','),
      )
      check('关闭旧窗口键 插入 键:$0', closeOld?.textEdit?.newText === '"关闭旧窗口":$0', JSON.stringify(closeOld?.textEdit?.newText))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换窗口("界面.nui", {"关闭旧窗口":<|>})`)
      const labels = items.map((x) => x.label)
      const yes = items.find((x) => x.label === '真')
      check('切换窗口 布尔值补 真/假', labels.includes('真') && labels.includes('假'), labels.join(','))
      check('布尔值补全 真, "$0"', yes?.textEdit?.newText === '真, "$0"', JSON.stringify(yes?.textEdit?.newText))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.切换窗口("界面.nui", {"界面名":"<|>"})`)
      const labels = items.map((x) => x.label)
      check('切换窗口 界面名值补目标 .nui 界面', labels.includes('主界面') && labels.includes('设置界面'), labels.join(','))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.返回界面({"动画":"<|>"})`)
      const labels = items.map((x) => x.label)
      check('返回界面 动画选项补全', labels.includes('无') && labels.includes('渐入'), labels.join(','))
    }
    {
      const items = await completionAt(`${nuiHead}NUI.取控件(窗口A, "<|>")`)
      const labels = items.map((x) => x.label)
      check('取控件 组件 id 补全含两个界面的组件', ['按钮1', '标题1', '编辑框1', '按钮2', '标题2'].every((k) => labels.includes(k)), labels.join(','))
    }
    // ---------- 其它库同类选项字典补全(HTTP.流打开 / UI.造动画 / 渲染.合成器) ----------
    {
      const items = await completionAt('HTTP.流打开("http://x", {<|>})')
      const labels = items.map((x) => x.label)
      const method = items.find((x) => x.label === '方法')
      const headers = items.find((x) => x.label === '头')
      check('HTTP.流打开 选项键补全', ['方法', '头', '体'].every((k) => labels.includes(k)), labels.join(','))
      check('HTTP.流打开 方法带引号/头不带引号',
        method?.textEdit?.newText === '"方法":"$0"' && headers?.textEdit?.newText === '"头":$0',
        JSON.stringify([method?.textEdit?.newText, headers?.textEdit?.newText]),
      )
    }
    {
      const items = await completionAt('UI.造动画("面板x", {<|>})')
      const labels = items.map((x) => x.label)
      check('UI.造动画 选项键补全', ['时长', '曲线'].every((k) => labels.includes(k)), labels.join(','))
    }
    {
      const items = await completionAt('UI.造动画("面板x", {"曲线":"<|>"})')
      const labels = items.map((x) => x.label)
      const smooth = items.find((x) => x.label === '丝滑')
      check('UI.造动画 曲线值补全', ['线性', '丝滑', '缓入', '缓出', '回弹'].every((k) => labels.includes(k)), labels.join(','))
      check('UI.造动画 枚举值补全带引号+逗号', smooth?.textEdit?.newText === '"丝滑", "$0"', JSON.stringify(smooth?.textEdit?.newText))
    }
    {
      const items = await completionAt('渲染.合成器(440, 500, {<|>})')
      const labels = items.map((x) => x.label)
      check('渲染.合成器 第三参选项键补全', ['音调', '波形', '音量', '振荡器', '包络', 'EQ', '延迟', '混响', '扫频'].every((k) => labels.includes(k)), labels.join(','))
    }
    {
      const items = await completionAt('渲染.合成器(440, 500, {"波形":"<|>"})')
      const labels = items.map((x) => x.label)
      check('渲染.合成器 波形枚举值补全', ['正弦', '三角', '锯齿', '方波', '白噪'].every((k) => labels.includes(k)), labels.join(','))
    }
  } finally {
    try {
      rmSync(fixture, { recursive: true, force: true })
    } catch {
      // ignore
    }
  }
  console.log(`\n== LSP NUI 补全回归: ${pass} passed, ${fail} failed ==`)
  process.exit(fail ? 1 : 0)
}

main().catch((err) => {
  console.error(err)
  process.exit(1)
})
