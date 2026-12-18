// .xtui 界面文件数据模型与纯函数操作(不碰 DOM,可单测)
// 文件形态(类 JSON,UTF-8):
//   { name, title, width, height, background, code?,
//     components: [ { id, type, layout: { x, y, w, h }, props: {...}, children: [...] } ] }
// 布局先用绝对定位(layout 的 x/y/w/h);子项坐标相对父容器内容区。

import { DEFAULT_BACKGROUND, widgetDef } from './schema'

export interface XtuiLayout {
  x?: number
  y?: number
  w?: number
  h?: number
}

export interface XtuiComponent {
  id: string
  type: string
  layout?: XtuiLayout
  props?: Record<string, unknown>
  children?: XtuiComponent[]
}

export interface XtuiWindow {
  name: string
  title?: string
  width?: number
  height?: number
  background?: string
  code?: string
  components: XtuiComponent[]
  [extra: string]: unknown
}

export interface FoundComp {
  comp: XtuiComponent
  parent: XtuiComponent | null
  index: number
}

export interface ParseOk {
  ok: true
  doc: XtuiWindow
}
export interface ParseErr {
  ok: false
  error: string
}
export type ParseResult = ParseOk | ParseErr

export interface Rect {
  x: number
  y: number
  w: number
  h: number
}

function isObj(v: unknown): v is Record<string, unknown> {
  return typeof v === 'object' && v !== null && !Array.isArray(v)
}

function numOr(v: unknown, fallback: number): number {
  return typeof v === 'number' && Number.isFinite(v) ? v : fallback
}

export function cloneDoc(doc: XtuiWindow): XtuiWindow {
  return JSON.parse(JSON.stringify(doc)) as XtuiWindow
}

/** 解析 .xtui 文本;失败给出中文原因(不抛异常) */
export function parseXtui(text: string): ParseResult {
  let raw: unknown
  try {
    raw = JSON.parse(text.replace(/^\uFEFF/, ''))
  } catch (e) {
    return { ok: false, error: `界面文件不是合法的 JSON:${e instanceof Error ? e.message : String(e)}` }
  }
  if (!isObj(raw)) return { ok: false, error: '界面文件顶层必须是一个对象(含 name / width / height / components)' }
  if (!Array.isArray(raw.components)) return { ok: false, error: '界面文件缺少 components 数组' }
  const doc: XtuiWindow = {
    ...raw,
    name: typeof raw.name === 'string' && raw.name ? raw.name : '主窗口',
    components: raw.components as XtuiComponent[],
  }
  if (typeof doc.width !== 'number') doc.width = 360
  if (typeof doc.height !== 'number') doc.height = 240
  if (typeof doc.background !== 'string' || !doc.background) doc.background = DEFAULT_BACKGROUND
  if (typeof doc.title !== 'string') doc.title = doc.name
  // 校验组件树基本结构,把问题定位到具体组件
  const bad = validateTree(doc.components)
  if (bad) return { ok: false, error: bad }
  return { ok: true, doc }
}

function validateTree(list: unknown[]): string | null {
  const seen = new Set<string>()
  const visit = (arr: unknown[]): string | null => {
    for (const item of arr) {
      if (!isObj(item)) return 'components 里出现了非对象项'
      if (typeof item.id !== 'string' || !item.id) return '有组件缺少 id'
      if (typeof item.type !== 'string' || !item.type) return `组件 ${item.id} 缺少 type`
      if (seen.has(item.id)) return `组件编号重复:${item.id}`
      seen.add(item.id)
      if (item.children !== undefined) {
        if (!Array.isArray(item.children)) return `组件 ${item.id} 的 children 不是数组`
        const sub = visit(item.children)
        if (sub) return sub
      }
    }
    return null
  }
  return visit(list)
}

const TOP_ORDER = ['name', 'title', 'width', 'height', 'background', 'code', 'components']

/** 稳定序列化:顶层键按规范序,其余未知键排后;组件固定 id/type/layout/props/children;2 空格缩进 */
export function serializeXtui(doc: XtuiWindow): string {
  const out: Record<string, unknown> = {}
  for (const k of TOP_ORDER) {
    if (doc[k] !== undefined) out[k] = doc[k]
  }
  for (const k of Object.keys(doc).sort()) {
    if (!(k in out) && doc[k] !== undefined) out[k] = doc[k]
  }
  out.components = (doc.components || []).map(serializeComp)
  return JSON.stringify(out, null, 2) + '\n'
}

function serializeComp(c: XtuiComponent): Record<string, unknown> {
  const o: Record<string, unknown> = { id: c.id, type: c.type }
  o.layout = serializeLayout(c)
  const props: Record<string, unknown> = {}
  if (c.props) {
    for (const k of Object.keys(c.props)) {
      if (c.props[k] !== undefined) props[k] = c.props[k]
    }
  }
  o.props = props
  o.children = (c.children || []).map(serializeComp)
  return o
}

function serializeLayout(c: XtuiComponent): XtuiLayout {
  const r = getLayout(c)
  return { x: r.x, y: r.y, w: r.w, h: r.h }
}

/** 取组件的绝对定位矩形;缺省值:位置 0,尺寸用该控件类型默认宽高 */
export function getLayout(c: XtuiComponent): Rect {
  const def = widgetDef(c.type)
  const l = c.layout || {}
  return {
    x: numOr(l.x, 0),
    y: numOr(l.y, 0),
    w: numOr(l.w, def?.defaultW ?? 100),
    h: numOr(l.h, def?.defaultH ?? 32),
  }
}

export function findComponent(doc: XtuiWindow, id: string): FoundComp | null {
  const visit = (arr: XtuiComponent[], parent: XtuiComponent | null): FoundComp | null => {
    for (let i = 0; i < arr.length; i++) {
      const c = arr[i]
      if (c.id === id) return { comp: c, parent, index: i }
      if (c.children) {
        const sub = visit(c.children, c)
        if (sub) return sub
      }
    }
    return null
  }
  return visit(doc.components, null)
}

export function walkComponents(
  doc: XtuiWindow,
  fn: (comp: XtuiComponent, parent: XtuiComponent | null, depth: number, index: number) => void,
): void {
  const visit = (arr: XtuiComponent[], parent: XtuiComponent | null, depth: number): void => {
    arr.forEach((c, i) => {
      fn(c, parent, depth, i)
      if (c.children) visit(c.children, c, depth + 1)
    })
  }
  visit(doc.components, null, 0)
}

export function collectIds(doc: XtuiWindow): Set<string> {
  const ids = new Set<string>()
  walkComponents(doc, (c) => ids.add(c.id))
  return ids
}

/** 按控件类型生成不与现有编号冲突的新 id:按钮1、按钮2… */
export function nextId(doc: XtuiWindow, type: string): string {
  const used = collectIds(doc)
  for (let n = 1; n < 100000; n++) {
    const id = `${type}${n}`
    if (!used.has(id)) return id
  }
  return `${type}${Date.now()}`
}

function makeComponent(doc: XtuiWindow, type: string, x: number, y: number): XtuiComponent {
  const def = widgetDef(type)
  return {
    id: nextId(doc, type),
    type,
    layout: { x, y, w: def?.defaultW ?? 100, h: def?.defaultH ?? 32 },
    props: def ? { ...def.defaultProps } : {},
    children: [],
  }
}

/** 添加组件:parentId 为容器 id 时加进该容器(坐标相对容器),否则加到根;返回新文档与新组件 id */
export function addComponent(
  doc: XtuiWindow,
  type: string,
  parentId: string | null,
  x: number,
  y: number,
): { doc: XtuiWindow; id: string } {
  const next = cloneDoc(doc)
  const comp = makeComponent(next, type, Math.round(x), Math.round(y))
  if (parentId) {
    const f = findComponent(next, parentId)
    if (f && widgetDef(f.comp.type)?.container) {
      f.comp.children = f.comp.children || []
      f.comp.children.push(comp)
      return { doc: next, id: comp.id }
    }
  }
  next.components.push(comp)
  return { doc: next, id: comp.id }
}

export function removeComponent(doc: XtuiWindow, id: string): XtuiWindow {
  const next = cloneDoc(doc)
  const remove = (arr: XtuiComponent[]): boolean => {
    const i = arr.findIndex((c) => c.id === id)
    if (i >= 0) {
      arr.splice(i, 1)
      return true
    }
    for (const c of arr) {
      if (c.children && remove(c.children)) return true
    }
    return false
  }
  remove(next.components)
  return next
}

function replanIds(comp: XtuiComponent, doc: XtuiWindow): void {
  comp.id = nextId(doc, comp.type)
  if (comp.children) {
    for (const c of comp.children) replanIds(c, doc)
    // 子项在分配时已逐个登记,无需额外处理
  }
}

/** 复制组件(含子树,子项重新编号),副本偏移 12px 插在原组件之后 */
export function duplicateComponent(doc: XtuiWindow, id: string): { doc: XtuiWindow; id?: string } {
  const next = cloneDoc(doc)
  const f = findComponent(next, id)
  if (!f) return { doc: next }
  const copy = JSON.parse(JSON.stringify(f.comp)) as XtuiComponent
  copy.id = ''
  copy.layout = { ...getLayout(copy), x: getLayout(copy).x + 12, y: getLayout(copy).y + 12 }
  const arr = f.parent?.children || next.components
  // 先把 copy 放进数组让 nextId 能看到已占用的编号
  arr.splice(f.index + 1, 0, copy)
  copy.id = nextId(next, copy.type)
  if (copy.children) {
    for (const c of copy.children) replanIds(c, next)
  }
  return { doc: next, id: copy.id }
}

export function renameComponent(doc: XtuiWindow, oldId: string, newId: string): { ok: boolean; doc: XtuiWindow; error?: string } {
  const raw = newId.trim()
  if (!raw) return { ok: false, doc, error: '编号不能为空' }
  if (/\s|[."\\]/.test(raw)) return { ok: false, doc, error: '编号不能含空格、引号、点或反斜杠(它要拼进信号处理函名)' }
  if (raw === oldId) return { ok: true, doc }
  if (collectIds(doc).has(raw)) return { ok: false, doc, error: `编号 ${raw} 已被占用` }
  const next = cloneDoc(doc)
  const f = findComponent(next, oldId)
  if (!f) return { ok: false, doc, error: `找不到组件 ${oldId}` }
  f.comp.id = raw
  return { ok: true, doc: next }
}

export type ZOrderMode = 'top' | 'up' | 'down' | 'bottom'

/** 调整组件在同一父级里的次序(数组末位最上层;次序影响遮挡与信号注册无关) */
export function reorderComponent(doc: XtuiWindow, id: string, mode: ZOrderMode): XtuiWindow {
  const next = cloneDoc(doc)
  const f = findComponent(next, id)
  if (!f) return next
  const arr = f.parent?.children || next.components
  const i = f.index
  let j = i
  if (mode === 'top') j = arr.length - 1
  else if (mode === 'bottom') j = 0
  else if (mode === 'up') j = Math.min(arr.length - 1, i + 1)
  else j = Math.max(0, i - 1)
  if (j === i) return next
  const [item] = arr.splice(i, 1)
  arr.splice(j, 0, item)
  return next
}

export function updateLayout(doc: XtuiWindow, id: string, patch: Partial<XtuiLayout>): XtuiWindow {
  const next = cloneDoc(doc)
  const f = findComponent(next, id)
  if (!f) return next
  const cur = getLayout(f.comp)
  const merged: Rect = {
    x: patch.x !== undefined ? patch.x : cur.x,
    y: patch.y !== undefined ? patch.y : cur.y,
    w: patch.w !== undefined ? patch.w : cur.w,
    h: patch.h !== undefined ? patch.h : cur.h,
  }
  if (merged.w < 4) merged.w = 4
  if (merged.h < 4) merged.h = 4
  f.comp.layout = { x: Math.round(merged.x), y: Math.round(merged.y), w: Math.round(merged.w), h: Math.round(merged.h) }
  return next
}

/** 设置或删除组件属性(value 传 undefined 表示删除该属性) */
export function updateProp(doc: XtuiWindow, id: string, key: string, value: unknown): XtuiWindow {
  const next = cloneDoc(doc)
  const f = findComponent(next, id)
  if (!f) return next
  if (value === undefined) {
    if (f.comp.props) delete f.comp.props[key]
    return next
  }
  f.comp.props = f.comp.props || {}
  f.comp.props[key] = value
  return next
}

export function updateWindowMeta(
  doc: XtuiWindow,
  patch: Partial<Pick<XtuiWindow, 'name' | 'title' | 'width' | 'height' | 'background'>>,
): XtuiWindow {
  const next = cloneDoc(doc)
  if (patch.name !== undefined) next.name = patch.name
  if (patch.title !== undefined) next.title = patch.title
  if (patch.width !== undefined) next.width = patch.width
  if (patch.height !== undefined) next.height = patch.height
  if (patch.background !== undefined) next.background = patch.background
  return next
}

/** 颜色校验:#RRGGBB */
export function isHexColor(s: string): boolean {
  return /^#[0-9a-fA-F]{6}$/.test(s)
}
