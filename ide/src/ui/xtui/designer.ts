// .xtui 界面设计器 —— 画布/组件树/属性区/右键菜单(纯 DOM,不依赖外部框架)
// 界面文件是类 JSON 的 .xtui(绝对定位);所有修改经 Monaco 模型整体替换写回(单步可撤销、走既有保存链路)。
import './designer.css'
import {
  addComponent, cloneDoc, duplicateComponent, findComponent, getLayout, isHexColor,
  parseXtui, removeComponent, renameComponent, reorderComponent, serializeXtui,
  updateLayout, updateProp, updateWindowMeta, walkComponents,
  type Rect, type XtuiComponent, type XtuiWindow, type ZOrderMode,
} from './model'
import { DEFAULT_BACKGROUND, WIDGET_GROUPS, WIDGETS, propsForType, widgetDef, type PropDef, type SignalDef, type WidgetDef } from './schema'

export interface XtuiDesignerHooks {
  getActive(): { path: string; text: string } | null
  /** 整文替换当前模型;模型已被外部改动时返回 false(由设计器重读) */
  replaceAll(oldText: string, newText: string): boolean
  /** 「实现/打开信号代码」:参数为窗口对象、组件、信号定义(由 IDE 决定代码文件并插入函数骨架) */
  openSignal(win: XtuiWindow, comp: XtuiComponent, signal: SignalDef): void
  toast?(msg: string, kind?: 'ok' | 'err'): void
}

type DragState =
  | { kind: 'move'; id: string; startX: number; startY: number; orig: Rect; el: HTMLElement }
  | { kind: 'resize'; id: string; startX: number; startY: number; orig: Rect; el: HTMLElement }

function basename(p: string): string {
  const i = Math.max(p.lastIndexOf('\\'), p.lastIndexOf('/'))
  return i >= 0 ? p.slice(i + 1) : p
}

export class XtuiDesigner {
  private root: HTMLElement
  private toolbar: HTMLElement
  private titleEl: HTMLElement
  private sizeEl: HTMLElement
  private paletteEl: HTMLElement
  private treeEl: HTMLElement
  private canvasWrap: HTMLElement
  private canvasEl: HTMLElement
  private propsEl: HTMLElement
  private errorEl: HTMLElement
  private ctxEl: HTMLElement
  private bodyEl: HTMLElement

  private openPath: string | null = null
  private rawText = ''
  private doc: XtuiWindow | null = null
  private parseError = ''
  private selectedId: string | null = null
  private drag: DragState | null = null

  constructor(private host: HTMLElement, private hooks: XtuiDesignerHooks) {
    this.root = el('div', 'xu-designer')
    this.toolbar = el('div', 'xu-toolbar')
    this.titleEl = el('span', 'xu-title')
    this.sizeEl = el('span', 'xu-sub')
    const hint = el('span', 'xu-hint')
    hint.textContent = '单击选中 · 拖动移动 · 右下角手柄改尺寸 · 右键菜单 · Del 删除 · Ctrl+D 复制 · 方向键微调'
    this.toolbar.append(this.titleEl, this.sizeEl, hint)

    this.bodyEl = el('div', 'xu-body')
    this.paletteEl = el('aside', 'xu-palette')
    const center = el('section', 'xu-center')
    this.treeEl = el('div', 'xu-tree')
    this.canvasWrap = el('div', 'xu-canvas-wrap')
    this.canvasEl = el('div', 'xu-canvas')
    this.errorEl = el('div', 'xu-error hidden')
    this.canvasWrap.append(this.canvasEl)
    center.append(this.treeEl, this.canvasWrap, this.errorEl)
    this.propsEl = el('aside', 'xu-props')
    this.bodyEl.append(this.paletteEl, center, this.propsEl)
    this.ctxEl = el('div', 'xu-ctx hidden')
    this.root.append(this.toolbar, this.bodyEl, this.ctxEl)
    this.host.append(this.root)

    this.buildPalette()
    this.bindGlobalEvents()
  }

  // ---------- 对外接口 ----------

  /** 激活 .xtui 文件时调用:读当前模型文本,解析并渲染(文件或文本变化时重建) */
  open(): void {
    const active = this.hooks.getActive()
    if (!active) return
    if (this.openPath === active.path && this.rawText === active.text && this.doc) {
      this.host.classList.remove('hidden')
      return
    }
    this.openPath = active.path
    this.rawText = active.text
    this.loadText(active.text)
    this.host.classList.remove('hidden')
  }

  /** 模型内容变化(设计器写回 / 撤销重做 / 外部改写)时重读并重绘 */
  refreshIfOpen(): void {
    if (this.host.classList.contains('hidden')) return
    const active = this.hooks.getActive()
    if (!active) return
    if (active.path !== this.openPath) {
      this.openPath = active.path
      this.selectedId = null
      this.rawText = active.text
      this.loadText(active.text)
      return
    }
    if (active.text !== this.rawText) {
      this.rawText = active.text
      this.loadText(active.text)
    }
  }

  close(): void {
    this.host.classList.add('hidden')
    this.hideCtx()
  }

  // ---------- 内部:加载与提交 ----------

  private loadText(text: string): void {
    const r = parseXtui(text)
    if (!r.ok) {
      this.doc = null
      this.parseError = r.error
      this.selectedId = null
      this.render()
      return
    }
    this.parseError = ''
    this.doc = r.doc
    if (this.selectedId && !findComponent(this.doc, this.selectedId)) this.selectedId = null
    this.render()
  }

  private commit(next: XtuiWindow): void {
    const old = this.rawText
    const text = serializeXtui(next)
    if (text === old) {
      this.render()
      return
    }
    if (!this.hooks.replaceAll(old, text)) {
      this.hooks.toast?.('界面文件已被外部修改,已重新读取', 'err')
      const active = this.hooks.getActive()
      if (active) {
        this.rawText = active.text
        this.loadText(active.text)
      }
      return
    }
    this.doc = next
    this.rawText = text
    this.render()
  }

  private selected(): XtuiComponent | null {
    if (!this.doc || !this.selectedId) return null
    return findComponent(this.doc, this.selectedId)?.comp ?? null
  }

  private select(id: string | null): void {
    this.selectedId = id
    this.render()
  }

  // ---------- 渲染 ----------

  private render(): void {
    const win = this.doc
    if (!win) {
      this.titleEl.textContent = this.openPath ? `界面设计器 · ${basename(this.openPath)}` : '界面设计器'
      this.sizeEl.textContent = ''
      this.treeEl.innerHTML = ''
      this.canvasEl.innerHTML = ''
      this.canvasEl.style.width = '0px'
      this.canvasEl.style.height = '0px'
      this.propsEl.innerHTML = ''
      this.errorEl.textContent = this.parseError || '没有可显示的界面文件'
      this.errorEl.classList.remove('hidden')
      this.canvasWrap.classList.add('hidden')
      return
    }
    this.errorEl.classList.add('hidden')
    this.canvasWrap.classList.remove('hidden')
    this.titleEl.textContent = `界面设计器 · ${basename(this.openPath || win.name)}`
    this.sizeEl.textContent = `${win.width ?? 360} × ${win.height ?? 240}`
    this.renderTree(win)
    this.renderCanvas(win)
    this.renderProps(win)
  }

  private buildPalette(): void {
    this.paletteEl.innerHTML = ''
    const head = el('div', 'xu-pane-head')
    head.textContent = '控件'
    this.paletteEl.append(head)
    for (const group of WIDGET_GROUPS) {
      const g = el('div', 'xu-pal-group')
      const gt = el('div', 'xu-pal-title')
      gt.textContent = group
      g.append(gt)
      for (const w of WIDGETS.filter((x) => x.group === group)) {
        const btn = el('button', 'xu-pal-item') as HTMLButtonElement
        btn.type = 'button'
        btn.title = `添加「${w.type}」(选中容器时加进容器)`
        const ico = el('i', `codicon ${w.icon}`)
        const tx = el('span')
        tx.textContent = w.type
        btn.append(ico, tx)
        btn.addEventListener('click', () => this.addNew(w.type))
        g.append(btn)
      }
      this.paletteEl.append(g)
    }
  }

  private renderTree(win: XtuiWindow): void {
    this.treeEl.innerHTML = ''
    const head = el('div', 'xu-pane-head')
    const count = { n: 0 }
    walkComponents(win, () => { count.n++ })
    head.textContent = `组件树(${count.n})`
    this.treeEl.append(head)
    const list = el('div', 'xu-tree-list')
    walkComponents(win, (c, _parent, depth) => {
      const row = el('div', 'xu-tree-row' + (c.id === this.selectedId ? ' selected' : ''))
      row.style.paddingLeft = `${6 + depth * 14}px`
      const def = widgetDef(c.type)
      const ico = el('i', `codicon ${def?.icon ?? 'codicon-symbol-misc'}`)
      const idEl = el('span', 'xu-tree-id')
      idEl.textContent = c.id
      const typeEl = el('span', 'xu-tree-type')
      typeEl.textContent = c.type
      row.append(ico, idEl, typeEl)
      row.addEventListener('click', (ev) => {
        ev.stopPropagation()
        this.select(c.id)
      })
      row.addEventListener('contextmenu', (ev) => {
        ev.preventDefault()
        ev.stopPropagation()
        this.select(c.id)
        this.showCompMenu(ev.clientX, ev.clientY, c.id)
      })
      list.append(row)
    })
    this.treeEl.append(list)
  }

  private renderCanvas(win: XtuiWindow): void {
    this.canvasEl.innerHTML = ''
    this.canvasEl.style.width = `${win.width ?? 360}px`
    this.canvasEl.style.height = `${win.height ?? 240}px`
    this.canvasEl.style.background = win.background || DEFAULT_BACKGROUND
    const visit = (arr: XtuiComponent[], parentEl: HTMLElement): void => {
      for (const c of arr) {
        const r = getLayout(c)
        const box = el('div', 'xu-comp')
        box.dataset.id = c.id
        box.style.left = `${r.x}px`
        box.style.top = `${r.y}px`
        box.style.width = `${r.w}px`
        box.style.height = `${r.h}px`
        this.paintComp(box, c, r)
        if (c.id === this.selectedId) {
          box.classList.add('selected')
          const handle = el('div', 'xu-resize')
          handle.dataset.handle = '1'
          box.append(handle)
          if (!(c.props && c.props['可见'] === false)) box.classList.remove('hidden')
        }
        if (c.props && c.props['可见'] === false) box.classList.add('dimmed')
        box.addEventListener('mousedown', (ev) => this.onCompMouseDown(ev, c.id, box))
        box.addEventListener('dblclick', (ev) => {
          ev.stopPropagation()
          const def = widgetDef(c.type)
          if (def?.signal) this.hooks.openSignal(win, c, def.signal)
        })
        box.addEventListener('contextmenu', (ev) => {
          ev.preventDefault()
          ev.stopPropagation()
          this.select(c.id)
          this.showCompMenu(ev.clientX, ev.clientY, c.id)
        })
        parentEl.append(box)
        if (c.children && c.children.length) visit(c.children, box)
      }
    }
    visit(win.components, this.canvasEl)
  }

  /** 画布上的近似外观(真机效果以 NUI/LVGL 为准):只求能看清位置、尺寸与主要配色 */
  private paintComp(box: HTMLElement, c: XtuiComponent, r: Rect): void {
    const p = c.props || {}
    const bg = typeof p['底色'] === 'string' ? p['底色'] : ''
    const fg = typeof p['字色'] === 'string' ? p['字色'] : ''
    const radius = typeof p['圆角'] === 'number' ? p['圆角'] : -1
    const borderW = typeof p['边框宽'] === 'number' ? p['边框宽'] : -1
    const borderC = typeof p['边框色'] === 'string' ? p['边框色'] : ''
    const fontSize = typeof p['字号'] === 'number' ? p['字号'] : 14
    if (bg) box.style.background = bg
    if (fg) box.style.color = fg
    if (radius >= 0) box.style.borderRadius = `${radius}px`
    if (borderW > 0) box.style.border = `${borderW}px solid ${borderC || '#888'}`
    if (typeof p['字号'] === 'number') box.style.fontSize = `${fontSize}px`
    const txt = (v: unknown, fallback = ''): string => (typeof v === 'string' ? v : fallback)
    switch (c.type) {
      case '容器':
        box.classList.add('t-container')
        break
      case '文本':
        box.classList.add('t-text')
        box.textContent = txt(p['内容'])
        break
      case '按钮':
        box.classList.add('t-button')
        box.textContent = txt(p['标题'], '按钮')
        break
      case '编辑框':
        box.classList.add('t-input')
        box.textContent = txt(p['内容']) || txt(p['提示'])
        if (!txt(p['内容'])) box.classList.add('placeholder')
        break
      case '复选框': {
        box.classList.add('t-check')
        const chk = el('span', 'xu-chk' + (p['选中'] === true ? ' on' : ''))
        const t = el('span')
        t.textContent = txt(p['文本'], '复选框')
        box.append(chk, t)
        break
      }
      case '开关': {
        box.classList.add('t-switch' + (p['选中'] === true ? ' on' : ''))
        const knob = el('span', 'xu-knob')
        box.append(knob)
        break
      }
      case '滑块': {
        box.classList.add('t-slider')
        const min = typeof p['最小'] === 'number' ? p['最小'] : 0
        const max = typeof p['最大'] === 'number' ? p['最大'] : 100
        const val = typeof p['值'] === 'number' ? p['值'] : 0
        const t = max > min ? Math.max(0, Math.min(1, (val - min) / (max - min))) : 0
        const fill = el('div', 'xu-fill')
        fill.style.width = `${Math.round(t * 100)}%`
        const knob = el('div', 'xu-slider-knob')
        knob.style.left = `calc(${Math.round(t * 100)}% - 8px)`
        box.append(fill, knob)
        break
      }
      case '进度条': {
        box.classList.add('t-bar')
        const min = typeof p['最小'] === 'number' ? p['最小'] : 0
        const max = typeof p['最大'] === 'number' ? p['最大'] : 100
        const val = typeof p['值'] === 'number' ? p['值'] : 0
        const t = max > min ? Math.max(0, Math.min(1, (val - min) / (max - min))) : 0
        const fill = el('div', 'xu-fill')
        fill.style.width = `${Math.round(t * 100)}%`
        box.append(fill)
        break
      }
      case '圆弧': {
        box.classList.add('t-arc')
        break
      }
      case '下拉框': {
        box.classList.add('t-select')
        const opts = Array.isArray(p['选项']) ? p['选项'] : []
        const idx = typeof p['选中序号'] === 'number' ? p['选中序号'] : 0
        const label = el('span')
        label.textContent = typeof opts[idx] === 'string' ? (opts[idx] as string) : ''
        const arrow = el('i', 'codicon codicon-chevron-down')
        box.append(label, arrow)
        break
      }
      case '指示灯':
        box.classList.add('t-led')
        break
      case '加载指示器':
        box.classList.add('t-spinner')
        break
      default:
        box.classList.add('t-text')
        box.textContent = c.type
    }
    if (c.type === '容器' && r.w <= 0 && r.h <= 0) box.style.minWidth = '40px'
  }

  private renderProps(win: XtuiWindow): void {
    this.propsEl.innerHTML = ''
    const head = el('div', 'xu-pane-head')
    const comp = this.selected()
    head.textContent = comp ? `属性 · ${comp.id}` : '窗口'
    this.propsEl.append(head)
    const form = el('div', 'xu-form')
    if (!comp) {
      this.formText(form, '窗口名', win.name, (v) => { if (v.trim()) this.edit((d) => updateWindowMeta(d, { name: v.trim() })) })
      this.formText(form, '标题', win.title ?? '', (v) => this.edit((d) => updateWindowMeta(d, { title: v })))
      this.formNumber(form, '宽', win.width ?? 360, (v) => this.edit((d) => updateWindowMeta(d, { width: Math.max(80, Math.round(v)) })))
      this.formNumber(form, '高', win.height ?? 240, (v) => this.edit((d) => updateWindowMeta(d, { height: Math.max(60, Math.round(v)) })))
      this.formColor(form, '背景', win.background ?? DEFAULT_BACKGROUND, (v) => this.edit((d) => updateWindowMeta(d, { background: v })))
      this.propsEl.append(form)
      return
    }
    const def = widgetDef(comp.type)
    this.formText(form, '编号', comp.id, (v) => {
      const r = renameComponent(this.doc!, comp.id, v)
      if (!r.ok) {
        this.hooks.toast?.(r.error || '改名失败', 'err')
        this.render()
        return
      }
      if (this.selectedId === comp.id) this.selectedId = v.trim()
      this.commit(r.doc)
    }, '改编号后请同步修改已写的信号处理函名')
    const lay = getLayout(comp)
    this.formNumber(form, 'X', lay.x, (v) => this.edit((d) => updateLayout(d, comp.id, { x: Math.round(v) })))
    this.formNumber(form, 'Y', lay.y, (v) => this.edit((d) => updateLayout(d, comp.id, { y: Math.round(v) })))
    this.formNumber(form, '宽', lay.w, (v) => this.edit((d) => updateLayout(d, comp.id, { w: Math.round(v) })))
    this.formNumber(form, '高', lay.h, (v) => this.edit((d) => updateLayout(d, comp.id, { h: Math.round(v) })))
    for (const pd of propsForType(comp.type)) {
      const cur = comp.props ? comp.props[pd.key] : undefined
      this.formProp(form, comp, pd, cur)
    }
    this.propsEl.append(form)
    if (def?.signal) {
      const sect = el('div', 'xu-signal')
      const st = el('div', 'xu-pal-title')
      st.textContent = '信号'
      const btn = el('button', 'xu-btn') as HTMLButtonElement
      btn.type = 'button'
      btn.textContent = `实现 / 打开「${def.signal.name}」代码`
      btn.title = `在代码文件里插入或跳转到 函 ${win.name}.${comp.id}.${def.signal.name}(${def.signal.param})`
      btn.addEventListener('click', () => this.hooks.openSignal(win, comp, def.signal!))
      const tip = el('div', 'xu-signal-tip')
      tip.textContent = `函 ${win.name}.${comp.id}.${def.signal.name}(${def.signal.param})`
      sect.append(st, btn, tip)
      this.propsEl.append(sect)
    }
  }

  // ---------- 属性控件 ----------

  private fieldRow(form: HTMLElement, label: string, title?: string): HTMLElement {
    const row = el('div', 'xu-row')
    const lb = el('label', 'xu-label')
    lb.textContent = label
    if (title) lb.title = title
    row.append(lb)
    form.append(row)
    return row
  }

  private formText(form: HTMLElement, label: string, value: string, onCommit: (v: string) => void, title?: string): void {
    const row = this.fieldRow(form, label, title)
    const input = el('input', 'xu-input') as HTMLInputElement
    input.type = 'text'
    input.value = value
    input.addEventListener('change', () => onCommit(input.value))
    input.addEventListener('keydown', (ev) => { if (ev.key === 'Enter') input.blur() })
    row.append(input)
  }

  private formNumber(form: HTMLElement, label: string, value: number, onCommit: (v: number) => void): void {
    const row = this.fieldRow(form, label)
    const input = el('input', 'xu-input') as HTMLInputElement
    input.type = 'number'
    input.value = String(value)
    input.addEventListener('change', () => {
      const n = Number(input.value)
      if (!Number.isFinite(n)) {
        this.hooks.toast?.(`${label} 必须是数字`, 'err')
        input.value = String(value)
        return
      }
      onCommit(n)
    })
    row.append(input)
  }

  private formColor(form: HTMLElement, label: string, value: string, onCommit: (v: string) => void): void {
    const row = this.fieldRow(form, label)
    const input = el('input', 'xu-input') as HTMLInputElement
    input.type = 'text'
    input.value = value
    const sw = el('input', 'xu-color') as HTMLInputElement
    sw.type = 'color'
    sw.value = isHexColor(value) ? value : '#000000'
    input.addEventListener('change', () => {
      const v = input.value.trim()
      if (!isHexColor(v)) {
        this.hooks.toast?.('颜色格式应为 #RRGGBB', 'err')
        input.value = value
        return
      }
      onCommit(v)
    })
    sw.addEventListener('change', () => {
      input.value = sw.value.toUpperCase()
      onCommit(sw.value.toUpperCase())
    })
    row.append(input, sw)
  }

  private formProp(form: HTMLElement, comp: XtuiComponent, pd: PropDef, cur: unknown): void {
    if (pd.kind === 'text') {
      this.formText(form, pd.label, typeof cur === 'string' ? cur : '', (v) => this.edit((d) => updateProp(d, comp.id, pd.key, v)))
      return
    }
    if (pd.kind === 'number') {
      const v = typeof cur === 'number' ? cur : 0
      this.formNumber(form, pd.label, v, (n) => this.edit((d) => updateProp(d, comp.id, pd.key, n)))
      return
    }
    if (pd.kind === 'color') {
      this.formColor(form, pd.label, typeof cur === 'string' ? cur : '#FFFFFF', (v) => this.edit((d) => updateProp(d, comp.id, pd.key, v)))
      return
    }
    if (pd.kind === 'bool') {
      const row = this.fieldRow(form, pd.label)
      const cb = el('input', 'xu-check') as HTMLInputElement
      cb.type = 'checkbox'
      cb.checked = cur === true
      cb.addEventListener('change', () => this.edit((d) => updateProp(d, comp.id, pd.key, cb.checked)))
      row.append(cb)
      return
    }
    // options:多行文本 ↔ 字符串数组
    const row = this.fieldRow(form, pd.label)
    const ta = el('textarea', 'xu-textarea') as HTMLTextAreaElement
    ta.rows = 4
    ta.value = Array.isArray(cur) ? cur.map((x) => String(x)).join('\n') : typeof cur === 'string' ? cur : ''
    ta.addEventListener('change', () => {
      const arr = ta.value.split(/\r?\n/).filter((l) => l.length > 0)
      this.edit((d) => updateProp(d, comp.id, pd.key, arr))
    })
    row.append(ta)
  }

  // ---------- 动作 ----------

  private edit(fn: (doc: XtuiWindow) => XtuiWindow): void {
    if (!this.doc) return
    this.commit(fn(cloneDoc(this.doc)))
  }

  private addNew(type: string): void {
    if (!this.doc) return
    const sel = this.selected()
    let parentId: string | null = null
    let x = 16
    let y = 16
    if (sel && widgetDef(sel.type)?.container) {
      parentId = sel.id
      const kids = sel.children || []
      x = 12 + kids.length * 8
      y = 12 + kids.length * 8
    } else {
      const n = this.doc.components.length
      x = 16 + (n % 8) * 12
      y = 16 + (n % 8) * 12
    }
    const r = addComponent(this.doc, type, parentId, x, y)
    this.selectedId = r.id
    this.commit(r.doc)
  }

  private deleteSelected(): void {
    if (!this.doc || !this.selectedId) return
    const id = this.selectedId
    const next = removeComponent(this.doc, id)
    this.selectedId = null
    this.commit(next)
  }

  private duplicateSelected(): void {
    if (!this.doc || !this.selectedId) return
    const r = duplicateComponent(this.doc, this.selectedId)
    if (r.id) this.selectedId = r.id
    this.commit(r.doc)
  }

  private nudgeSelected(dx: number, dy: number): void {
    if (!this.doc || !this.selectedId) return
    const f = findComponent(this.doc, this.selectedId)
    if (!f) return
    const r = getLayout(f.comp)
    this.commit(updateLayout(this.doc, this.selectedId, { x: r.x + dx, y: r.y + dy }))
  }

  // ---------- 画布拖拽 ----------

  private onCompMouseDown(ev: MouseEvent, id: string, box: HTMLElement): void {
    if (ev.button !== 0 || !this.doc) return
    ev.stopPropagation()
    const onHandle = (ev.target as HTMLElement).dataset.handle === '1'
    if (this.selectedId !== id) this.select(id)
    // select() 会重绘画布,点击到的旧节点已脱离文档:拖拽对象要换成重绘后的新节点
    const live = (this.canvasEl.querySelector('.xu-comp.selected') as HTMLElement | null) || box
    const f = findComponent(this.doc, id)
    if (!f) return
    const orig = getLayout(f.comp)
    this.drag = {
      kind: onHandle ? 'resize' : 'move',
      id, startX: ev.clientX, startY: ev.clientY, orig,
      el: live,
    }
    ev.preventDefault()
  }

  private onDocMouseMove(ev: MouseEvent): void {
    const d = this.drag
    if (!d) return
    const dx = ev.clientX - d.startX
    const dy = ev.clientY - d.startY
    if (d.kind === 'move') {
      d.el.style.left = `${Math.round(d.orig.x + dx)}px`
      d.el.style.top = `${Math.round(d.orig.y + dy)}px`
    } else {
      d.el.style.width = `${Math.max(4, Math.round(d.orig.w + dx))}px`
      d.el.style.height = `${Math.max(4, Math.round(d.orig.h + dy))}px`
    }
  }

  private onDocMouseUp(ev: MouseEvent): void {
    const d = this.drag
    if (!d || !this.doc) return
    this.drag = null
    const dx = ev.clientX - d.startX
    const dy = ev.clientY - d.startY
    if (Math.round(dx) === 0 && Math.round(dy) === 0) return
    if (d.kind === 'move') {
      this.commit(updateLayout(this.doc, d.id, { x: Math.round(d.orig.x + dx), y: Math.round(d.orig.y + dy) }))
    } else {
      this.commit(updateLayout(this.doc, d.id, {
        w: Math.max(4, Math.round(d.orig.w + dx)),
        h: Math.max(4, Math.round(d.orig.h + dy)),
      }))
    }
  }

  // ---------- 右键菜单 ----------

  private ctxItem(label: string, enabled: boolean, fn: () => void): HTMLElement {
    const it = el('div', 'xu-ctx-item' + (enabled ? '' : ' disabled'))
    it.textContent = label
    if (enabled) it.addEventListener('click', (ev) => { ev.stopPropagation(); this.hideCtx(); fn() })
    return it
  }

  private showCtx(x: number, y: number, items: HTMLElement[]): void {
    this.ctxEl.innerHTML = ''
    for (const it of items) this.ctxEl.append(it)
    this.ctxEl.classList.remove('hidden')
    const rect = this.root.getBoundingClientRect()
    const maxX = Math.max(0, rect.width - 190)
    const maxY = Math.max(0, rect.height - 40 - items.length * 26)
    this.ctxEl.style.left = `${Math.min(x - rect.left, maxX)}px`
    this.ctxEl.style.top = `${Math.min(y - rect.top, maxY)}px`
  }

  private hideCtx(): void {
    this.ctxEl.classList.add('hidden')
  }

  private showCompMenu(x: number, y: number, id: string): void {
    const doc = this.doc
    if (!doc) return
    const f = findComponent(doc, id)
    if (!f) return
    const def = widgetDef(f.comp.type)
    const comp = f.comp
    const items: HTMLElement[] = []
    items.push(this.ctxItem('属性', true, () => {
      const inp = this.propsEl.querySelector('input.xu-input') as HTMLInputElement | null
      inp?.focus()
      inp?.select()
    }))
    if (def?.signal) {
      items.push(this.ctxItem(`实现信号「${def.signal.name}」`, true, () => this.hooks.openSignal(doc, comp, def.signal!)))
    }
    items.push(this.ctxItem('复制组件 (Ctrl+D)', true, () => { this.selectedId = id; this.duplicateSelected() }))
    items.push(this.ctxItem('复制组件名', true, () => {
      void navigator.clipboard?.writeText(id).catch(() => undefined)
      this.hooks.toast?.(`已复制组件名:${id}`, 'ok')
    }))
    items.push(this.ctxItem('重命名(右侧编号栏)', true, () => {
      const inputs = this.propsEl.querySelectorAll('input.xu-input') as NodeListOf<HTMLInputElement>
      inputs[0]?.focus()
      inputs[0]?.select()
    }))
    items.push(this.ctxItem('删除组件 (Del)', true, () => { this.selectedId = id; this.deleteSelected() }))
    const sep = el('div', 'xu-ctx-sep')
    items.push(sep)
    items.push(this.ctxItem('置顶', f.index < ((f.parent?.children || doc.components).length - 1), () => this.edit((d) => reorderComponent(d, id, 'top' as ZOrderMode))))
    items.push(this.ctxItem('上移一层', f.index < ((f.parent?.children || doc.components).length - 1), () => this.edit((d) => reorderComponent(d, id, 'up'))))
    items.push(this.ctxItem('下移一层', f.index > 0, () => this.edit((d) => reorderComponent(d, id, 'down'))))
    items.push(this.ctxItem('置底', f.index > 0, () => this.edit((d) => reorderComponent(d, id, 'bottom'))))
    this.showCtx(x, y, items)
  }

  private showCanvasMenu(x: number, y: number, canvasX: number, canvasY: number): void {
    if (!this.doc) return
    const items: HTMLElement[] = []
    const title = el('div', 'xu-ctx-title')
    title.textContent = '在此处添加控件'
    items.push(title)
    for (const w of WIDGETS) {
      items.push(this.ctxItem(`${w.type}`, true, () => {
        if (!this.doc) return
        const r = addComponent(this.doc, w.type, null, canvasX, canvasY)
        this.selectedId = r.id
        this.commit(r.doc)
      }))
    }
    this.showCtx(x, y, items)
  }

  // ---------- 全局事件 ----------

  private bindGlobalEvents(): void {
    this.canvasEl.addEventListener('mousedown', (ev) => {
      if (ev.button === 0 && ev.target === this.canvasEl) this.select(null)
    })
    this.canvasEl.addEventListener('contextmenu', (ev) => {
      if (ev.target !== this.canvasEl) return
      ev.preventDefault()
      const rect = this.canvasEl.getBoundingClientRect()
      this.showCanvasMenu(ev.clientX, ev.clientY, Math.round(ev.clientX - rect.left), Math.round(ev.clientY - rect.top))
    })
    document.addEventListener('mousemove', (ev) => this.onDocMouseMove(ev))
    document.addEventListener('mouseup', (ev) => this.onDocMouseUp(ev))
    document.addEventListener('mousedown', (ev) => {
      if (!this.ctxEl.classList.contains('hidden') && !this.ctxEl.contains(ev.target as Node)) this.hideCtx()
    })
    window.addEventListener('keydown', (ev) => {
      if (this.host.classList.contains('hidden') || this.drag) return
      const t = ev.target as HTMLElement | null
      if (t && (t.tagName === 'INPUT' || t.tagName === 'TEXTAREA')) return
      if (!this.doc) return
      if (ev.key === 'Delete' || ev.key === 'Backspace') {
        if (this.selectedId) {
          ev.preventDefault()
          this.deleteSelected()
        }
      } else if ((ev.ctrlKey || ev.metaKey) && ev.key.toLowerCase() === 'd') {
        if (this.selectedId) {
          ev.preventDefault()
          this.duplicateSelected()
        }
      } else if (ev.key === 'Escape') {
        this.select(null)
        this.hideCtx()
      } else if (this.selectedId && ['ArrowLeft', 'ArrowRight', 'ArrowUp', 'ArrowDown'].includes(ev.key)) {
        ev.preventDefault()
        const step = ev.shiftKey ? 10 : 1
        const dx = ev.key === 'ArrowLeft' ? -step : ev.key === 'ArrowRight' ? step : 0
        const dy = ev.key === 'ArrowUp' ? -step : ev.key === 'ArrowDown' ? step : 0
        this.nudgeSelected(dx, dy)
      }
    })
  }
}

function el(tag: string, cls = ''): HTMLElement {
  const e = document.createElement(tag)
  if (cls) e.className = cls
  return e
}

export type { WidgetDef }
