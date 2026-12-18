// 编辑器标签页:打开/激活/脏标记/保存/关闭(关闭脏文档先确认)
import * as monaco from 'monaco-editor';
import { languageIdForPath } from '../lang/xt';
import * as backend from '../backend';
import { basename } from '../util';
import { dropTargetByX, moveTab } from './tab-order';

export interface TabHooks {
  onDidOpen(path: string, text: string): void;
  onDidChange(path: string, text: string): void;
  onDidSave(path: string): void;
  onDidClose(path: string): void;
  onActivate(path: string | null): void;
  /** 标签集合/活动标签/预览态变化(会话持久化用) */
  onSessionChange?(): void;
  /** 标签页右键菜单;坐标为视口坐标 */
  onContextMenu?(path: string, x: number, y: number): void;
}

export interface TabSessionState {
  tabs: string[];
  active: string | null;
  preview: string | null;
}

export interface RevealTarget {
  line: number;
  column: number;
}

interface OpenDoc {
  path: string;
  model: monaco.editor.ITextModel;
  tabEl: HTMLElement;
  savedText: string;
}export class TabManager {
  private docs = new Map<string, OpenDoc>();
  private encodings = new Map<string, string>();
  private order: string[] = [];
  private activePath: string | null = null;
  /** 单击文件树产生的预览标签(唯一);编辑/双击后转正 */
  private previewPath: string | null = null;
  /** 标签页拖拽排序状态(按住标签左右拖动改顺序;松手写回会话) */
  private tabDrag: {
    path: string;
    tabEl: HTMLElement;
    startX: number;
    startY: number;
    moved: boolean;
  } | null = null;
  /** 拖拽结束后抑制被拖标签的一次点击,避免松手误激活;仅针对该路径 */
  private suppressTabClickPath: string | null = null;

  constructor(
    private tabBar: HTMLElement,
    private editor: monaco.editor.IStandaloneCodeEditor,
    private hooks: TabHooks,
    private confirmDiscard: (path: string) => Promise<boolean>,
  ) {
    editor.onDidChangeModelContent(() => {
      const doc = this.active();
      if (!doc) return;
      if (this.previewPath === doc.path) this.pin(doc.path);
      this.refreshDirty(doc);
      this.hooks.onDidChange(doc.path, doc.model.getValue());
    });
    window.addEventListener('pointermove', (e) => this.onTabPointerMove(e));
    window.addEventListener('pointerup', () => this.finishTabDrag());
    window.addEventListener('pointercancel', () => this.finishTabDrag());
  }

  private beginTabDrag(ev: PointerEvent, path: string, tabEl: HTMLElement): void {
    if (ev.button !== 0) return;
    if ((ev.target as HTMLElement).closest('.tclose')) return;
    this.tabDrag = { path, tabEl, startX: ev.clientX, startY: ev.clientY, moved: false };
  }

  private onTabPointerMove(ev: PointerEvent): void {
    const drag = this.tabDrag;
    if (!drag) return;
    if ((ev.buttons & 1) === 0) {
      this.finishTabDrag();
      return;
    }
    if (!drag.moved) {
      const dx = ev.clientX - drag.startX;
      const dy = ev.clientY - drag.startY;
      // 横向阈值:避免按住标签时手抖触发排序;竖向优先留给页面滚动/其它交互
      if (Math.abs(dx) < 6 || Math.abs(dx) < Math.abs(dy)) return;
      drag.moved = true;
      drag.tabEl.classList.add('tab-dragging');
      this.tabBar.classList.add('tab-reordering');
      document.body.classList.add('tab-reordering');
      try {
        drag.tabEl.setPointerCapture(ev.pointerId);
      } catch {
        // 指针已释放/不支持捕获时不影响窗口级监听
      }
    }
    ev.preventDefault();
    const target = dropTargetByX(this.order, drag.path, ev.clientX, (p) => {
      const el = this.docs.get(p)?.tabEl;
      if (!el) return null;
      const r = el.getBoundingClientRect();
      return { left: r.left, right: r.right };
    });
    const next = moveTab(this.order, drag.path, target);
    if (next.join('\u0000') !== this.order.join('\u0000')) {
      this.order = next;
      // DOM 顺序与 order 保持一致(appendChild 移动已存在节点,不重建标签)
      for (const p of this.order) {
        const el = this.docs.get(p)?.tabEl;
        if (el) this.tabBar.appendChild(el);
      }
    }
    // 靠近标签栏两端时自动滚动,便于拖到屏幕外的标签
    const bar = this.tabBar.getBoundingClientRect();
    if (ev.clientX < bar.left + 24) this.tabBar.scrollLeft = Math.max(0, this.tabBar.scrollLeft - 12);
    else if (ev.clientX > bar.right - 24) this.tabBar.scrollLeft += 12;
  }

  private finishTabDrag(): void {
    const drag = this.tabDrag;
    this.tabDrag = null;
    if (!drag) return;
    drag.tabEl.classList.remove('tab-dragging');
    this.tabBar.classList.remove('tab-reordering');
    document.body.classList.remove('tab-reordering');
    if (drag.moved) {
      this.suppressTabClickPath = drag.path;
      const draggedPath = drag.path;
      window.setTimeout(() => {
        if (this.suppressTabClickPath === draggedPath) this.suppressTabClickPath = null;
      }, 250);
      this.hooks.onSessionChange?.();
    }
  }

  private active(): OpenDoc | undefined {
    return this.activePath ? this.docs.get(this.activePath) : undefined;
  }

  getActivePath(): string | null {
    return this.activePath;
  }

  isOpen(path: string): boolean {
    return this.docs.has(path);
  }

  getAllPaths(): string[] {
    return [...this.order];
  }

  getSessionState(): TabSessionState {
    return { tabs: [...this.order], active: this.activePath, preview: this.previewPath };
  }

  isPreview(path: string): boolean {
    return this.previewPath === path;
  }

  /** 显式固定预览标签(标签右键「固定标签页」用) */
  pinTab(path: string): void {
    this.pin(path);
  }

  /** 依次关闭多个标签;单个脏标签仍会弹保存确认 */
  async closeMany(paths: string[]): Promise<void> {
    for (const p of paths) {
      if (this.docs.has(p)) await this.close(p);
    }
  }

  async closeOthers(path: string): Promise<void> {
    await this.closeMany(this.order.filter((p) => p !== path));
  }

  async closeRight(path: string): Promise<void> {
    const idx = this.order.indexOf(path);
    if (idx < 0) return;
    await this.closeMany(this.order.slice(idx + 1));
  }

  async closeSaved(): Promise<void> {
    await this.closeMany(this.order.filter((p) => !this.isDirty(p)));
  }

  async closeAll(): Promise<void> {
    await this.closeMany([...this.order]);
  }

  getText(path: string): string | null {
    const doc = this.docs.get(path);
    return doc ? doc.model.getValue() : null;
  }

  getEncoding(path: string): string | null {
    return this.encodings.get(path) ?? null;
  }

  /** 最后一次成功读/存盘的文本(外部修改检测基线;不含未保存编辑) */
  getSavedText(path: string): string | null {
    return this.docs.get(path)?.savedText ?? null;
  }

  /** 用户确认“重新加载”后从磁盘覆盖缓冲区,丢弃未保存编辑;不触发关闭确认。 */
  async reloadFromDisk(path: string): Promise<boolean> {
    const doc = this.docs.get(path);
    if (!doc) return false;
    const res = await backend.fsReadFile(path);
    doc.model.setValue(res.text);
    doc.savedText = res.text;
    this.encodings.set(path, res.encoding);
    this.refreshDirty(doc);
    return true;
  }

  async reopenWith(path: string, encoding: string): Promise<void> {
    const doc = this.docs.get(path);
    if (!doc) return;
    if (this.isDirty(path)) {
      const ok = await this.confirmDiscard(path);
      if (!ok) return;
    }
    const text = await backend.fsReadFileAs(path, encoding);
    doc.model.setValue(text);
    doc.savedText = text;
    this.encodings.set(path, encoding);
    this.refreshDirty(doc);
  }

  async saveWithEncoding(path: string, encoding: string): Promise<void> {
    if (!this.docs.has(path)) return;
    this.encodings.set(path, encoding);
    await this.save(path);
  }

  getActiveText(): string | null {
    const doc = this.active();
    return doc ? doc.model.getValue() : null;
  }

  isDirty(path: string): boolean {
    const doc = this.docs.get(path);
    return doc ? doc.model.getValue() !== doc.savedText : false;
  }

  /** 所有未保存路径(关窗拦截与 Rust 侧未保存标志同步用) */
  dirtyPaths(): string[] {
    const out: string[] = [];
    for (const [p, doc] of this.docs) {
      if (doc.model.getValue() !== doc.savedText) out.push(p);
    }
    return out;
  }

  /** AI 写文件后的编辑器刷新:仅当缓冲区未脏时从磁盘重载;已脏保留用户未保存的修改。 */
  async reloadIfClean(path: string): Promise<'reloaded' | 'dirty' | 'unopened'> {
    const doc = this.docs.get(path);
    if (!doc) return 'unopened';
    if (this.isDirty(path)) return 'dirty';
    const res = await backend.fsReadFile(path);
    doc.model.setValue(res.text);
    doc.savedText = res.text;
    this.encodings.set(path, res.encoding);
    this.refreshDirty(doc);
    return 'reloaded';
  }

  async openFile(path: string, reveal?: RevealTarget, preview = false): Promise<void> {
    const existing = this.docs.get(path);
    if (existing) {
      this.activate(path);
      if (!preview) this.pin(path);
      if (reveal) this.reveal(existing.model, reveal);
      return;
    }
    const previousPreview = this.previewPath;
    const res = await backend.fsReadFile(path);
    const text = res.text;
    const uri = monaco.Uri.file(path);
    const languageId = languageIdForPath(path);
    let model = monaco.editor.getModel(uri);
    if (model) {
      model.setValue(text);
      if (model.getLanguageId() !== languageId) monaco.editor.setModelLanguage(model, languageId);
    } else {
      model = monaco.editor.createModel(text, languageId, uri);
    }
    const tabEl = this.buildTab(path);
    this.tabBar.appendChild(tabEl);
    this.docs.set(path, { path, model, tabEl, savedText: text });
    this.encodings.set(path, res.encoding);
    this.order.push(path);
    // 旧预览若有未保存修改,先转正,不能被新预览状态覆盖
    const promotePrevious =
      preview && !!previousPreview && previousPreview !== path && this.docs.has(previousPreview) &&
      this.isDirty(previousPreview);
    if (promotePrevious) this.pin(previousPreview);
    if (preview) {
      this.previewPath = path;
      tabEl.classList.add('preview');
    } else {
      tabEl.classList.remove('preview');
    }
    this.hooks.onDidOpen(path, text);
    this.activate(path);
    // 新预览替换旧预览(旧预览干净时丢弃;脏的已在上面转正)
    if (preview && previousPreview && previousPreview !== path && !promotePrevious && this.docs.has(previousPreview)) {
      this.discardDoc(previousPreview);
    }
    this.hooks.onSessionChange?.();
    if (reveal) this.reveal(model, reveal);
  }

  /** 预览标签 → 正式标签(双击、编辑内容时自动调用) */
  private pin(path: string): void {
    if (this.previewPath !== path) return;
    this.previewPath = null;
    this.docs.get(path)?.tabEl.classList.remove('preview');
    this.hooks.onSessionChange?.();
  }

  /** 丢弃一个干净标签(仅内部替换预览用;不弹保存确认) */
  private discardDoc(path: string): void {
    const doc = this.docs.get(path);
    if (!doc) return;
    const idx = this.order.indexOf(path);
    if (idx >= 0) this.order.splice(idx, 1);
    this.docs.delete(path);
    if (this.previewPath === path) this.previewPath = null;
    if (this.activePath === path) this.activePath = null;
    doc.tabEl.remove();
    doc.model.dispose();
    this.hooks.onDidClose(path);
  }

  activate(path: string | null): void {
    if (path !== null && !this.docs.has(path)) return;
    this.activePath = path;
    for (const [p, doc] of this.docs) {
      doc.tabEl.classList.toggle('active', p === path);
    }
    const doc = this.active();
    this.editor.setModel(doc ? doc.model : null);
    this.hooks.onActivate(path);
    this.hooks.onSessionChange?.();
  }

  async save(path: string): Promise<void> {
    const doc = this.docs.get(path);
    if (!doc) return;
    const text = doc.model.getValue();
    await backend.fsWriteFile(path, text, this.encodings.get(path));
    doc.savedText = text;
    this.refreshDirty(doc);
    this.hooks.onDidSave(path);
  }

  async saveAll(): Promise<void> {
    for (const p of this.order) {
      if (this.isDirty(p)) await this.save(p);
    }
  }

  async close(path: string): Promise<boolean> {
    const doc = this.docs.get(path);
    if (!doc) return true;
    if (this.isDirty(path)) {
      const ok = await this.confirmDiscard(path);
      if (!ok) return false;
    }
    const idx = this.order.indexOf(path);
    this.order.splice(idx, 1);
    this.docs.delete(path);
    if (this.previewPath === path) this.previewPath = null;
    doc.tabEl.remove();
    if (this.activePath === path) {
      const next = this.order.length > 0 ? this.order[this.order.length - 1] : null;
      this.activate(next);
    }
    doc.model.dispose();
    this.hooks.onDidClose(path);
    this.hooks.onSessionChange?.();
    return true;
  }

  /**
   * 磁盘改名成功后调用:缓冲区内容与"未保存"状态原样保留,只换路径/标签名/模型 URI。
   *
   * 为什么不走 close()+openFile():close 遇到脏文档会弹"是否保存",而改名根本不该动内容。
   * 为什么必须重建 model:Monaco 的 model URI 不可变,而 LSP 侧按 `model.uri` 反推路径
   * (lsp/features.ts),继续用旧 model 会让诊断/跳转指向旧文件名。
   */
  renamePath(from: string, to: string): boolean {
    const doc = this.docs.get(from);
    if (!doc || this.docs.has(to)) return false;
    const text = doc.model.getValue();
    const wasActive = this.activePath === from;
    const view = wasActive ? this.editor.saveViewState() : null;

    const oldModel = doc.model;
    const uri = monaco.Uri.file(to);
    // 同名旧模型(极少见,例如上一次改名残留)直接用;否则新建同内容模型
    const languageId = languageIdForPath(to);
    const model = monaco.editor.getModel(uri) ?? monaco.editor.createModel(text, languageId, uri);
    if (model.getValue() !== text) model.setValue(text);
    if (model.getLanguageId() !== languageId) monaco.editor.setModelLanguage(model, languageId);

    doc.model = model;
    doc.path = to;
    this.docs.delete(from);
    this.docs.set(to, doc);
    const idx = this.order.indexOf(from);
    if (idx >= 0) this.order[idx] = to;
    const enc = this.encodings.get(from);
    if (enc !== undefined) {
      this.encodings.set(to, enc);
      this.encodings.delete(from);
    }
    // 先把编辑器切到新模型再 dispose 旧模型(避免编辑器还指着被销毁的模型)
    if (wasActive) {
      this.activePath = to;
      this.editor.setModel(model);
      if (view) this.editor.restoreViewState(view);
    }
    oldModel.dispose();
    // 标签元素里的点击/关闭回调闭包捕获了旧路径,必须重建元素而不是只改文字
    if (this.previewPath === from) this.previewPath = to;
    const fresh = this.buildTab(to);
    fresh.classList.toggle('active', wasActive);
    fresh.classList.toggle('preview', this.previewPath === to);
    doc.tabEl.replaceWith(fresh);
    doc.tabEl = fresh;
    this.refreshDirty(doc);

    // LSP:旧路径 didClose、新路径 didOpen(送的是当前缓冲区,含未保存修改)
    this.hooks.onDidClose(from);
    this.hooks.onDidOpen(to, text);
    if (wasActive) this.hooks.onActivate(to);
    this.hooks.onSessionChange?.();
    return true;
  }

  private refreshDirty(doc: OpenDoc): void {
    const dirty = doc.model.getValue() !== doc.savedText;
    doc.tabEl.classList.toggle('dirty', dirty);
  }

  private reveal(model: monaco.editor.ITextModel, target: RevealTarget): void {
    this.editor.revealLineInCenter(target.line);
    this.editor.setPosition({ lineNumber: target.line, column: target.column });
    this.editor.focus();
    void model;
  }

  private buildTab(path: string): HTMLElement {
    const tab = document.createElement('div');
    tab.className = 'tab';
    const name = document.createElement('span');
    name.className = 'tname';
    name.textContent = basename(path);
    name.title = path;
    const dot = document.createElement('span');
    dot.className = 'dirty';
    dot.textContent = '●';
    const closeBtn = document.createElement('span');
    closeBtn.className = 'tclose';
    const closeIco = document.createElement('i');
    closeIco.className = 'codicon codicon-close';
    closeBtn.appendChild(closeIco);
    tab.append(name, dot, closeBtn);
    tab.dataset.path = path;
    tab.addEventListener('pointerdown', (e) => this.beginTabDrag(e, path, tab));
    tab.addEventListener('click', () => {
      if (this.suppressTabClickPath === path) {
        this.suppressTabClickPath = null;
        return;
      }
      this.activate(path);
    });
    tab.addEventListener('contextmenu', (e) => {
      e.preventDefault();
      e.stopPropagation();
      this.activate(path);
      this.hooks.onContextMenu?.(path, e.clientX, e.clientY);
    });
    closeBtn.addEventListener('click', (e) => {
      e.stopPropagation();
      void this.close(path);
    });
    return tab;
  }
}
