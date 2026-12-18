// 玄铁铸造厂 v0.1 —— 主胶水层:装配布局/编辑器/LSP/终端/运行/铁铺/文件树
// 作用域纪律见 ide/AGENTS.md(调试器 UI / 插件系统 / Git 界面 = 禁区;界面设计器已按 .xtui 方案换代)
import * as monaco from 'monaco-editor';
import editorWorker from 'monaco-editor/esm/vs/editor/editor.worker?worker';
import jsonWorker from 'monaco-editor/esm/vs/language/json/json.worker?worker';
import cssWorker from 'monaco-editor/esm/vs/language/css/css.worker?worker';
import htmlWorker from 'monaco-editor/esm/vs/language/html/html.worker?worker';
import tsWorker from 'monaco-editor/esm/vs/language/typescript/ts.worker?worker';
import { open as pickDialog } from '@tauri-apps/plugin-dialog';
import { currentMonitor, getCurrentWindow, LogicalSize } from '@tauri-apps/api/window';
import { invoke } from '@tauri-apps/api/core';
import { getCurrentWebview } from '@tauri-apps/api/webview';
import { openUrl, revealItemInDir } from '@tauri-apps/plugin-opener';
import { getVersion } from '@tauri-apps/api/app';
import { initUpdater, manualCheck, resetSkip } from './update/updater';
import '@vscode/codicons/dist/codicon.css';
import { isMarkdownPath, isXtPath, registerXtLanguage } from './lang/xt';
import * as backend from './backend';
import {
  getSettings,
  loadSettings,
  resolveLspServer,
  resolveTiepm,
  resolveXtc,
  saveSettings,
} from './settings';
import { XtLspClient, type LspStatus } from './lsp/client';
import { attachLspFeatures } from './lsp/features';
import { initImeAutoSwitch } from './ime';
import { buildLayout, initMenus, initSplitters, initWindowControls } from './ui/layout';
import { TabManager } from './ui/tabs';
import { FileTree, isBinaryEditorPath, isRunnableFile } from './ui/filetree';
import { ProblemsPanel } from './ui/problems';
import { SelectionTools } from './ui/selection-tools';
import { XtuiDesigner } from './ui/xtui/designer';
import { type XtuiComponent, type XtuiWindow } from './ui/xtui/model';
import type { SignalDef } from './ui/xtui/schema';
import { MarkdownReader } from './ui/md-reader';
import { openDocsWindow } from './docs/bridge';
import {
  confirmBox,
  CONTEXT_SEP,
  promptText,
  showContextMenu,
  showCustomModal,
  showToast,
  type ContextMenuEntry,
} from './ui/dialogs';
import { TerminalPane } from './term/terminal';
import { Runner } from './run/run';
import { openTiepmWindow, cmpVer, loadTiepmIndex, tiepmInstallStart, type TiepmDonePayload } from './tiepm/tiepm';
import { PROJECT_TEMPLATES, createProject } from './templates';
import { basename, copyText, dirname, relativeTo } from './util';
import { ENCODINGS, defaultSettings, type AccountState, type FileNode, type TreeDisplay } from './types';
import * as accountApi from './account/account';
import { AiChatPanel, type ChatMsg } from './ai/aichat';
import { listen } from '@tauri-apps/api/event';
import { checkAndFetchDocs } from './ai/docs';
import { PreflightConsole } from './ui/preflight-console';

// 平台判据(模块级,全文件共用):WKWebView 的 UA 可能不含 Macintosh,platform 双保险
const isMac = navigator.platform === 'MacIntel' || navigator.userAgent.includes('Macintosh');
const isWin = navigator.userAgent.includes('Windows');
// 文件→打开新窗口:新窗口从欢迎页启动,不自动恢复主窗口工程/标签,避免会话互写
const newWindowMode = new URLSearchParams(location.search).get('new') === '1';
/** 可执行文件后缀:Windows=.exe,其他平台无后缀 */
const EXE = isWin ? '.exe' : '';
import { XUANTIE_PRIMER } from './ai/xuantie-primer';
import type { PreflightState } from './ai/aichat';
import { setAiLogEnabled, installGlobalErrorHooks } from './ai/log-bus';
import type { AiProvider } from './types';

// 眼睛按钮三态:循环顺序 完全显示 → 半显示 → 不显示
const EYE_ORDER: TreeDisplay[] = ['all', 'dim', 'hide'];
const EYE_META: Record<TreeDisplay, { icon: string; title: string }> = {
  all: { icon: 'codicon-eye', title: '文件树显示:完全显示(点击切换为半显示)' },
  dim: { icon: 'codicon-preview', title: '文件树显示:半显示,其余文件淡化并置尾(点击切换为不显示)' },
  hide: { icon: 'codicon-eye-closed', title: '文件树显示:仅认准文件(点击切换为完全显示)' },
};

function applyEye(): void {
  const meta = EYE_META[getSettings().treeDisplay ?? defaultSettings().treeDisplay];
  L.eyeIco.className = 'codicon ' + meta.icon;
  L.btnEye.title = meta.title;
}

// Monaco 各语言服务使用独立 worker:只挂 editor.worker 时,打开 .json 会把
// JSON 语言请求送进编辑器 worker,表现为大量
// “Cannot read properties of undefined (reading 'toUri')”。
(self as unknown as { MonacoEnvironment: monaco.Environment }).MonacoEnvironment = {
  getWorker: (_workerId: string, label: string) => {
    switch (label) {
      case 'json':
        return new jsonWorker();
      case 'css':
      case 'scss':
      case 'less':
        return new cssWorker();
      case 'html':
      case 'handlebars':
      case 'razor':
        return new htmlWorker();
      case 'typescript':
      case 'javascript':
        return new tsWorker();
      default:
        return new editorWorker();
    }
  },
};

registerXtLanguage();

const L = buildLayout(document.getElementById('app') as HTMLElement);
initSplitters(L, {
  onAiWidth: (w) => {
    void saveSettings({ ...getSettings(), ai: { ...getSettings().ai, dockWidth: w } });
  },
});

// AI 面板宽度恢复。必须在 boot() 的 loadSettings 之后执行——
// 模块作用域时设置文件尚未读入,getSettings() 只有默认值,恢复永远不会命中。
function restoreAiDockWidth(): void {
  const saved = getSettings().ai.dockWidth;
  if (typeof saved === 'number' && Number.isFinite(saved)) {
    const w = Math.min(800, Math.max(260, Math.round(saved)));
    document.documentElement.style.setProperty('--ai-w', w + 'px');
  }
}

// 全局错误陷阱:任何未捕获错误立即可见(不再静默死掉整个界面)
window.addEventListener('error', (e) => {
  showToast(`脚本错误: ${e.message}`, 'err');
});
window.addEventListener('unhandledrejection', (e) => {
  const reason = String(e.reason ?? '');
  // Tauri IPC 在窗口隐藏/销毁时取消挂起的 invoke 是正常语义(如 "canceled"),不是错误,不打扰用户
  // 注意:Tauri 实际返回 "Canceled: Canceled"(大写 C),过滤必须大小写不敏感
  if (reason.toLowerCase().includes('canceled') || reason.toLowerCase().includes('cancelled')) return;
  showToast(`异步错误: ${reason}`, 'err');
});
initWindowControls(L);

const editor = monaco.editor.create(L.monacoHost, {
  model: null,
  theme: 'xuantie-dark',
  fontSize: 14,
  fontFamily: '"Cascadia Mono", Consolas, "Microsoft YaHei UI", monospace',
  automaticLayout: true,
  minimap: { enabled: true },
  scrollBeyondLastLine: false,
  bracketPairColorization: { enabled: true },
  // 中文是主体字符:Monaco 的"歧义字符"高亮会给全文加点状下划线,必须关
  unicodeHighlight: { ambiguousCharacters: false, invisibleCharacters: false },
});

let workspace = '';
let entryFile = '';

const sbProject = document.getElementById('sb-project') as HTMLElement;
const sbLsp = document.getElementById('sb-lsp') as HTMLElement;
const sbCursor = document.getElementById('sb-cursor') as HTMLElement;
const sbLang = document.getElementById('sb-lang') as HTMLElement;

const lsp = new XtLspClient();
const problems = new ProblemsPanel(
  L.problemsHost,
  (p, line, column) => {
    openEditorFile(p, { line, column });
  },
  (text) => {
    setAiDock(true);
    aiPanel.addRef({ kind: 'problem', path: '问题项', text });
  },
);
// 外部修改检测:记住用户明确“保留当前内容”的磁盘文本,磁盘再变才重新询问
const externalDeclined = new Map<string, string>();
const tabs = new TabManager(
  L.tabbar,
  editor,
  {
    onDidOpen: (p, text) => {
      externalDeclined.delete(p);
      if (isXtPath(p)) lsp.didOpen(p, text);
      else problems.update(p, []);
      syncEditorView();
      syncUnsaved();
    },
    onDidChange: (p, text) => {
      if (isXtPath(p)) lsp.didChange(p, text);
      if (isMarkdownPath(p) && p === tabs.getActivePath()) syncEditorView();
      syncUnsaved();
    },
    onDidSave: (p) => {
      externalDeclined.delete(p);
      if (isXtPath(p)) lsp.didSave(p);
      syncUnsaved();
    },
    onDidClose: (p) => {
      externalDeclined.delete(p);
      if (isXtPath(p)) lsp.didClose(p);
      problems.update(p, []);
      renderProblemsBadge();
      syncUnsaved();
    },
    onActivate: () => {
      updateEncodingDisplay();
      syncEditorView();
      xtuiDesigner.refreshIfOpen();
    },
    onSessionChange: () => saveWorkspaceSession(),
    onContextMenu: (path, x, y) => showTabMenu(path, x, y),
  },
  (p) => confirmBox('关闭未保存', `${basename(p)} 有未保存的更改,放弃并关闭?`),
);
// Markdown 阅读器:默认渲染 .md,可切回源码;只在 .md 激活时占用编辑器区。
let mdReaderMode = true;
const mdReader = new MarkdownReader(L.markdownHost, {
  openFile: (p) => openEditorFile(p),
});
/** 统一编辑器打开入口:二进制文件只提示、不进编辑器;其它文件照常打开。 */
function openEditorFile(
  p: string,
  reveal?: { line: number; column: number },
  preview = false,
): void {
  if (isBinaryEditorPath(p)) {
    showToast('编辑器不支持打开二进制文件。\n你可以右键该文件点击“运行”来启动。', 'err');
    return;
  }
  void tabs.openFile(p, reveal, preview).catch((err: unknown) => showToast(`打开失败: ${String(err)}`, 'err'));
}

const term = new TerminalPane(L.termHost, L.termSessionBar, L.buildHost, L.outputHost);
// 一键运行/停止共用顶部一个按钮:会话开始与退出都回写按钮状态
term.onRunState = (running) => setRunButton(running);
const runner = new Runner(term, () => workspace);
// 启动时没有活动 .xt:先隐藏「运行」,等激活 .xt/运行会话后再显示。
syncRunButtonVisibility();

// ---- 智器对话(右侧 dock,Trae 式全高;会话按工程区持久化) ----
let aiDockOpen = false;
let aiSessionId: string | null = null;
const AI_HISTORY_REL = '.foundry\\sessions.json';

interface AiSession {
  id: string;
  title: string;
  updatedAt: number;
  messages: ChatMsg[];
}

async function loadAiSessions(): Promise<AiSession[]> {
  if (!workspace) return [];
  try {
    const r = await backend.fsReadFile(backend.joinPath(workspace, AI_HISTORY_REL));
    const j = JSON.parse(r.text) as { sessions?: AiSession[] };
    return Array.isArray(j.sessions) ? j.sessions : [];
  } catch {
    return [];
  }
}

async function persistAiConversation(
  msgs: ChatMsg[],
): Promise<void> {
  if (!workspace || msgs.length === 0) return;
  // 会话存储目录必须先建:fs_write_file 有父目录守卫,不建则永远写失败
  const dir = backend.joinPath(workspace, '.foundry');
  if (!(await backend.fsExists(dir))) await backend.fsCreateDir(dir);
  const sessions = await loadAiSessions();
  if (!aiSessionId) aiSessionId = `s-${Date.now()}`;
  const title = (msgs.find((m) => m.role === 'user')?.content ?? '会话').slice(0, 24);
  const rec: AiSession = { id: aiSessionId, title, updatedAt: Date.now(), messages: msgs };
  const i = sessions.findIndex((s) => s.id === aiSessionId);
  if (i >= 0) sessions[i] = rec;
  else sessions.unshift(rec);
  await backend.fsWriteFile(backend.joinPath(workspace, AI_HISTORY_REL), JSON.stringify({ sessions }, null, 2));
}

function setAiDock(open: boolean): void {
  aiDockOpen = open;
  L.aiDock.classList.toggle('open', open);
  // 兄弟节点选择器够不着,显式切分割条可见性(拖拽入口)
  L.aiSplit.style.display = open ? 'block' : 'none';
  if (open) {
    void runCloudCheck(false).then(() => updateAiGate());
    void refreshAiConfig();
    aiPanel.focus();
  }
  updateAiGate();
  if (getSettings().ui.aiDock !== open) {
    void saveSettings({ ...getSettings(), ui: { ...getSettings().ui, aiDock: open } }).catch(() => undefined);
  }
}

// 官方 AI 前端展示配置(名称/思考档位),来自社区 /api/ai/config,失败回落默认
let aiCfg = { name: '玄铁AI', thinking: ['off', 'low', 'high', 'max'], vision: false, video: false, ctxInput: 0, ctxOutput: 0, contactName: '', contactValue: '' };

async function refreshAiConfig(): Promise<void> {
  const base = getSettings().account.baseUrl.replace(/\/+$/, '');
  if (!base) return;
  try {
    const r = await backend.httpJson('GET', base + '/api/ai/config', null);
    const j = JSON.parse(r.body) as {
      ok?: boolean;
      data?: {
        name?: string;
        thinking?: string[];
        vision?: boolean;
        video?: boolean;
        ctxInput?: unknown;
        ctxOutput?: unknown;
        contactName?: unknown;
        contactValue?: unknown;
      };
    };
    if (j.ok && j.data) {
      const ctxNum = (v: unknown): number => (typeof v === 'number' && v > 0 ? Math.floor(v) : 0);
      aiCfg = {
        name: j.data.name || '玄铁AI',
        thinking: Array.isArray(j.data.thinking) && j.data.thinking.length > 0 ? j.data.thinking : aiCfg.thinking,
        vision: j.data.vision === true,
        video: j.data.video === true,
        ctxInput: ctxNum(j.data.ctxInput),
        ctxOutput: ctxNum(j.data.ctxOutput),
        contactName: typeof j.data.contactName === 'string' ? j.data.contactName : '',
        contactValue: typeof j.data.contactValue === 'string' ? j.data.contactValue : '',
      };
      aiPanel.refreshModelLabel();
      aiPanel.refreshThinkLabel();
    }
  } catch {
    // 离线/旧服务端:保持默认
  }
}

/** 后台玄铁基础认知块:启动时拉取覆盖本地缓存(离线沿用本地缓存/内置;后台留空不动)。 */
async function refreshAiPrimer(): Promise<void> {
  const base = getSettings().account.baseUrl.replace(/\/+$/, '');
  if (!base) return;
  try {
    const r = await backend.httpJson('GET', base + '/api/ai/primer', null);
    const j = JSON.parse(r.body) as { ok?: boolean; data?: { content?: unknown } };
    const content = j.ok && j.data && typeof j.data.content === 'string' ? j.data.content : '';
    if (content.trim()) await backend.primerWrite(content);
  } catch {
    // 离线/旧服务端:保留本地缓存或内置兜底
  }
}

// ---- 玄铁环境自检(打开工程后台自动跑;AI 轮次开始若未完则等待,结果注入环境快照) ----
let preflightState: PreflightState | null = null;
const pfConsole = new PreflightConsole();

// 界面设计器(.xtui,绝对定位):激活 .xtui 文件时自动占用编辑器区。
// 所有修改经 Monaco 模型整体替换写回(单步可撤销,保存/脏标记/会话恢复走既有标签链路)。
/** 信号代码文件:优先界面文件的 code 字段,否则 工程根/src/<窗口名>.xt;没有就新建骨架并插到文件末尾 */
async function openSignalStub(win: XtuiWindow, comp: XtuiComponent, signal: SignalDef): Promise<void> {
  if (!workspace) {
    showToast('先打开工程文件夹', 'err');
    return;
  }
  const winCode = typeof win.code === 'string' ? win.code.trim() : '';
  const rel = (winCode || `src/${win.name}.xt`).replace(/\\/g, '/');
  const codePath = backend.joinPath(workspace, rel);
  const fnName = `${win.name}.${comp.id}.${signal.name}`;
  let text = '';
  try {
    text = (await backend.fsReadFile(codePath)).text;
  } catch {
    text = `// 窗口「${win.name}」的信号逻辑\n`;
  }
  const eol = text.includes('\r\n') ? '\r\n' : '\n';
  const lines = text.split(/\r?\n/);
  let lineIdx = lines.findIndex((l) => l.includes(`函 ${fnName}(`));
  if (lineIdx < 0) {
    const stub = `函 ${fnName}(${signal.param}) {${eol}    ${eol}}${eol}`;
    text = text.length ? (text.endsWith('\n') ? text + eol + stub : text + eol + eol + stub) : stub;
    const dir = rel.includes('/') ? rel.slice(0, rel.lastIndexOf('/')) : '';
    if (dir) {
      const dirPath = backend.joinPath(workspace, dir);
      if (!(await backend.fsExists(dirPath))) await backend.fsCreateDir(dirPath);
    }
    await backend.fsWriteFile(codePath, text);
    lineIdx = text.split(/\r?\n/).findIndex((l) => l.includes(`函 ${fnName}(`));
  }
  openEditorFile(codePath, { line: Math.max(1, lineIdx + 1), column: 1 });
}

const xtuiDesigner = new XtuiDesigner(L.designerHost, {
  getActive: () => {
    const p = tabs.getActivePath();
    const text = editor.getModel()?.getValue();
    return p && text !== undefined ? { path: p, text } : null;
  },
  // 整文替换,单步可撤销:oldText 与编辑器现状不符(外部改过)时不写入,由设计器重读
  replaceAll: (oldText, newText) => {
    const model = editor.getModel();
    if (!model || model.getValue() !== oldText) return false;
    const last = model.getLineCount();
    editor.pushUndoStop();
    editor.executeEdits('xtui-designer', [
      { range: new monaco.Range(1, 1, last, model.getLineMaxColumn(last)), text: newText },
    ]);
    editor.pushUndoStop();
    return true;
  },
  openSignal: (win, comp, signal) => { void openSignalStub(win, comp, signal); },
  toast: (msg, kind) => showToast(msg, kind),
});

function isMarkdownActive(): boolean {
  const p = tabs.getActivePath();
  return p !== null && isMarkdownPath(p);
}

function isXtuiActive(): boolean {
  const p = tabs.getActivePath();
  return p !== null && p.toLowerCase().endsWith('.xtui');
}

/** 统一决定编辑器区显示:Markdown 阅读器 / 玄铁编辑器 / .xtui 界面设计器 三选一。 */
function syncEditorView(): void {
  const p = tabs.getActivePath();
  const md = p !== null && isMarkdownPath(p);
  const xu = isXtuiActive();
  const showReader = md && mdReaderMode;
  L.btnMdToggle.classList.toggle('hidden', !md);
  L.btnMdToggle.classList.toggle('active', showReader);
  sbLang.textContent = md ? 'Markdown' : xu ? '界面' : p !== null && isXtPath(p) ? '玄铁' : '纯文本';
  L.markdownHost.classList.toggle('hidden', !showReader);
  L.monacoHost.classList.toggle('hidden', showReader || xu);
  L.designerHost.classList.toggle('hidden', !xu);
  if (showReader && p !== null) {
    mdReader.show(p, tabs.getText(p) ?? '');
  } else {
    mdReader.hide();
  }
  if (xu) xtuiDesigner.open();
  else xtuiDesigner.close();
  const ico = L.btnMdToggle.querySelector('i');
  if (ico) ico.className = 'codicon ' + (showReader ? 'codicon-book' : 'codicon-code');
  syncRunButtonVisibility();
}

L.btnMdToggle.addEventListener('click', () => {
  if (!isMarkdownActive()) return;
  mdReaderMode = !mdReaderMode;
  syncEditorView();
});
window.addEventListener('keydown', (ev) => {
  if ((ev.ctrlKey || ev.metaKey) && ev.shiftKey && ev.key.toLowerCase() === 'm' && isMarkdownActive()) {
    ev.preventDefault();
    mdReaderMode = !mdReaderMode;
    syncEditorView();
  }
});
// 模型变更(设计器写回 / Ctrl+Z 撤销重做 / AI 改写 / Markdown 源码编辑)→ 同步视图与未保存计数
editor.onDidChangeModelContent(() => {
  if (isMarkdownActive()) syncEditorView();
  xtuiDesigner.refreshIfOpen();
  syncUnsaved();
});

/** 未保存计数同步给 Rust(关机拦截 WM_QUERYENDSESSION 需同步读取,读不到 JS 状态) */
function syncUnsaved(): void {
  void invoke('set_unsaved', { n: tabs.dirtyPaths().length }).catch(() => undefined);
}

/** 关窗三选:保存并关闭 / 直接关闭 / 取消 */
function unsavedDialog(count: number, names: string): Promise<'save' | 'close' | 'cancel'> {
  return showCustomModal(
    '退出铸造厂',
    (body, close) => {
      const msg = document.createElement('div');
      msg.textContent = `${count} 个文件有未保存的更改:${names}`;
      const foot = document.createElement('div');
      foot.className = 'm-foot';
      const bCancel = document.createElement('button');
      bCancel.className = 'mbtn';
      bCancel.textContent = '取消';
      bCancel.addEventListener('click', () => close('cancel'));
      const bClose = document.createElement('button');
      bClose.className = 'mbtn';
      bClose.textContent = '直接关闭';
      bClose.addEventListener('click', () => close('close'));
      const bSave = document.createElement('button');
      bSave.className = 'mbtn primary';
      bSave.textContent = '保存并关闭';
      bSave.addEventListener('click', () => close('save'));
      foot.append(bCancel, bClose, bSave);
      body.append(msg, foot);
    },
    '未保存的内容不会自动保留;选择后立即执行',
  ).then((v) => (v === 'save' || v === 'close' ? v : 'cancel'));
}

// 关窗拦截:Rust 已同步 prevent;macOS 无未保存时红点隐藏/放行销毁由 Rust 直接做(不依赖 UA 判据),
// 这里只阻止 JS 端自动 destroy;有未保存文件时询问后显式关闭(destroy 跳过本回调,避免自锁)。
void getCurrentWindow().onCloseRequested(async (event) => {
  // 注:原代码此变量为中文「脏」,已改为英文 dirty——本工程是 TypeScript(非中文编程语言),
  // 英文标识符更通用,故一并纠正。
  const dirty = tabs.dirtyPaths();
  if (dirty.length === 0) {
    if (isMac) event.preventDefault(); // 红点已由 Rust 隐藏;阻止 JS 端自动 destroy
    return; // 非 macOS 无脏:不 preventDefault → JS 端默认 destroy
  }
  event.preventDefault();
  const r = await unsavedDialog(dirty.length, dirty.map((p) => basename(p)).join('、'));
  if (r === 'cancel') return;
  if (r === 'save') {
    try {
      await tabs.saveAll();
    } catch (err) {
      showToast(`保存失败,已取消退出:${String(err)}`, 'err');
      return;
    }
  }
  // 询问后:macOS 红点语义=隐藏常驻(不销毁);非 macOS=正常关闭退出
  const win = getCurrentWindow();
  if (isMac) {
    await win.hide();
  } else {
    try {
      await win.destroy(); // 跳过本回调直接销毁(避免再次触发保存询问)
    } catch (err) {
      showToast(`关闭窗口失败:${String(err)}`, 'err');
    }
  }
});

// 关机拦截(系统发起):Rust 侧 WM_QUERYENDSESSION 见未保存数 >0 时阻止关机并发来事件;
// 这里前置窗口并提示,用户保存后再自行关机(系统会给"此应用阻止关机"的返回入口)。
void listen<number>('shutdown-blocked', (ev) => {
  void getCurrentWindow().setFocus().catch(() => undefined);
  showToast(`系统正在关机:${ev.payload} 个文件有未保存的更改,已阻止本次关机;请保存后再关机`, 'err');
});

/** 状态栏徽标(LSP 项右侧):running=橙/fail=红/ok=绿(5 分钟后自动隐藏)。 */
let pfHideTimer: number | undefined;
function setPreflightBadge(kind: 'running' | 'ok' | 'fail' | 'hidden'): void {
  const el = document.getElementById('sb-preflight');
  if (!el) return;
  window.clearTimeout(pfHideTimer);
  if (kind === 'hidden') {
    el.style.display = 'none';
    return;
  }
  el.style.display = '';
  const conf =
    kind === 'running'
      ? { dot: 'pending', text: '本地玄铁环境可用性校验中' }
      : kind === 'ok'
        ? { dot: 'ok', text: '本地玄铁环境正常' }
        : { dot: 'bad', text: '本地玄铁环境异常' };
  el.innerHTML = `<span class="dot ${conf.dot}"></span>`;
  el.appendChild(document.createTextNode(conf.text));
  el.title = '双击查看校验详情';
  if (kind === 'ok') {
    pfHideTimer = window.setTimeout(() => {
      el.style.display = 'none';
    }, 5 * 60 * 1000);
  }
}
document.getElementById('sb-preflight')?.addEventListener('dblclick', () => pfConsole.toggle());

async function startPreflight(): Promise<void> {
  const state: PreflightState = { running: true, promise: Promise.resolve(), result: null };
  preflightState = state; // 新一轮覆盖旧一轮(切工程重跑;旧 promise 结果将被丢弃)
  setPreflightBadge('running');
  pfConsole.begin();
  // 进度流:Rust 侧逐行发 preflight-progress(stage/log/done),控制台 CI 式呈现
  const un = await listen<unknown>('preflight-progress', (e) => {
    try {
      // 兼容两种载荷形态:JSON 字符串(现行约定)与已反序列化对象(旧构建)
      const raw = e.payload;
      const d = (typeof raw === 'string' ? JSON.parse(raw) : raw) as {
        type?: string;
        text?: string;
        tag?: string;
        ok?: boolean;
        ms?: number;
      };
      if (d.type === 'stage') pfConsole.stage(d.text ?? '');
      else if (d.type === 'log') pfConsole.line(d.tag ?? '', d.text ?? '');
      else if (d.type === 'done') pfConsole.finish(d.ok === true, d.ms ?? 0);
    } catch {
      // 单条进度解析失败忽略
    }
  });
  state.promise = (async () => {
    try {
      const xtc = await resolveXtc();
      if (!xtc) {
        if (preflightState !== state) return;
        state.result = { ok: false, items: [], detail: '未找到 xtc 编译器(设置 → 工具链路径)', ms: 0 };
        setPreflightBadge('fail');
        aiPanel.showPreflightWarning('本地环境自检无法执行:未找到 xtc 编译器,请在设置中配置');
        return;
      }
      const r = await backend.preflightRun(xtc);
      if (preflightState !== state) return; // 已有更新一轮,丢弃陈旧结果
      state.result = r;
      setPreflightBadge(r.ok ? 'ok' : 'fail');
      if (!r.ok) {
        const first = r.detail ? (r.detail.split('\n')[0] ?? '') : '探针未跑到收尾';
        aiPanel.showPreflightWarning(`本地玄铁环境自检未通过:${first}`);
      }
    } catch (err) {
      if (preflightState !== state) return;
      setPreflightBadge('fail');
      state.result = { ok: false, items: [], detail: String(err), ms: 0 };
      aiPanel.showPreflightWarning(`本地玄铁环境自检失败: ${err instanceof Error ? err.message : String(err)}`);
    } finally {
      state.running = false;
      void un();
    }
  })();
}

// Phase-2 DSH agent 内核:动态 import 入口。首次调用才加载 665KB 内核 chunk(独立分包,
// 不进主 chunk);Phase-3 面板接线时经 window.__xtDshLoadRuntime() 取得 runtime 模块。
// 挂 window 是刻意的集成缝:app 构建会 tree-shake 未被引用的 entry 导出,不挂就被整个摇掉。
export function loadDshRuntime(): Promise<typeof import('./ai/dsh/runtime')> {
  return import('./ai/dsh/runtime');
}
(window as unknown as Record<string, unknown>).__xtDshLoadRuntime = loadDshRuntime;

const aiPanel = new AiChatPanel(
  {
    msgs: L.aiMsgs,
    refChips: L.aiRefChips,
    attachBar: L.aiAttachBar,
    btnAttach: L.btnAiAttach,
    statsBar: L.aiStatsBar,
    statTurn: L.aiStatTurn,
    statUsage: L.aiStatUsage,
    statCtx: L.aiStatCtx,
    dock: L.aiDock,
    scrollBtn: L.aiScrollBottom,
    outline: L.aiOutline,
    input: L.aiInput,
    btnSend: L.btnAiSend,
    btnNew: L.btnAiNew,
    btnHistory: L.btnAiHistory,
    outlineBtn: L.btnAiOutline,
    btnSettings: L.btnAiSettings,
    btnClose: L.btnAiClose,
    modelBtn: L.aiModelBtn,
    agentBtn: L.aiAgentBtn,
    modeBtn: L.aiModeBtn,
    approvalsEl: L.aiApprovals,
    drag: L.aiDrag,
  },
  {
    listTargets: () => [
      { id: '官方', label: `${aiCfg.name}(官方)` },
      ...getSettings().ai.providers.map((p) => ({ id: p.name, label: `${p.name} · ${p.model}` })),
    ],
    getTarget: () => {
      const ai = getSettings().ai;
      const p = ai.providers.find((x) => x.name === ai.active);
      return p ? { kind: 'custom', provider: p } : { kind: 'official' };
    },
    setTarget: (id) => {
      void saveSettings({ ...getSettings(), ai: { ...getSettings().ai, active: id } }).then(() =>
        aiPanel.refreshModelLabel(),
      );
    },
    getThinking: () => getSettings().ai.thinking ?? 'off',
    setThinking: (v) => {
      void saveSettings({ ...getSettings(), ai: { ...getSettings().ai, thinking: v } });
    },
    listThinking: () => aiCfg.thinking,
    officialName: () => aiCfg.name,
    getAccount: () => getSettings().account,
    getOfficialMediaCaps: () => ({ vision: aiCfg.vision, video: aiCfg.video }),
    // 当前模型上下文配置(压缩阈值依据):自定义提供商用其设置,官方用社区后台下发;0 = 未配置
    getSupportContact: () => ({ name: aiCfg.contactName, value: aiCfg.contactValue }),
    getPrimer: async () => {
      try {
        const local = await backend.primerRead();
        if (local && local.trim()) return local;
      } catch {
        // 读缓存失败回落内置
      }
      return XUANTIE_PRIMER;
    },
    getFsAccess: () => getSettings().ai.fsAccess ?? 'deny',
    getXtcPath: () => resolveXtc(),
    getPreflight: () => preflightState,
    getModelContext: () => {
      const ai = getSettings().ai;
      const p = ai.providers.find((x) => x.name === ai.active);
      if (p) return { input: p.contextWindow ?? 0, output: p.maxOutput ?? 0 };
      return { input: aiCfg.ctxInput, output: aiCfg.ctxOutput };
    },
    openFileInEditor: (p) => {
      const abs = /^[A-Za-z]:[\\/]/.test(p) ? p : backend.joinPath(workspace, p);
      openEditorFile(abs);
    },
    getSessionId: () => {
      if (!aiSessionId) aiSessionId = `s-${Date.now()}`;
      return aiSessionId;
    },
    getWorkspace: () => workspace,
    getAgentMode: () => {
      const m = getSettings().ai.agentMode;
      return m === 'auto-edit' || m === 'full-control' ? m : 'confirm';
    },
    setAgentMode: (v) => {
      void saveSettings({ ...getSettings(), ai: { ...getSettings().ai, agentMode: v } });
    },
    getCmdWhitelist: () => getSettings().ai.cmdWhitelist ?? [],
    onFileWritten: (absPath) => {
      void reloadTree();
      void tabs.reloadIfClean(absPath).then((r) => {
        if (r === 'dirty') console.warn(`[AI 写文件] ${absPath} 缓冲区有未保存修改,未覆盖`);
      });
    },
    addCmdToken: (token) => {
      const ai = getSettings().ai;
      const list = ai.cmdWhitelist ?? [];
      if (list.some((w) => w.toLowerCase() === token.toLowerCase())) return;
      void saveSettings({ ...getSettings(), ai: { ...ai, cmdWhitelist: [...list, token] } });
    },
    onNewSession: () => {
      aiSessionId = null;
    },
    onConversationChange: (msgs) => {
      void persistAiConversation(msgs).catch((err: unknown) =>
        console.error('AI 会话保存失败', err),
      );
    },
    onOpenHistory: () => void aiHistoryModal(),
    onToggleOutline: () => aiPanel.toggleOutline(),
    onOpenProviders: () => void aiProvidersModal(),
    onClose: () => setAiDock(false),
  },
);
aiPanel.refreshModelLabel();

async function aiHistoryModal(): Promise<unknown> {
  if (!workspace) {
    showToast('先打开工程文件夹(会话历史按工程区存储)', 'err');
    return;
  }
  const sessions = await loadAiSessions();
  await showCustomModal(
    '会话历史',
    (body, close) => {
      if (sessions.length === 0) {
        const empty = document.createElement('div');
        empty.className = 'pkg-empty';
        empty.textContent = '当前工程还没有会话记录';
        body.appendChild(empty);
      }
      for (const s of sessions) {
        const row = document.createElement('div');
        row.className = 'pkg-row';
        const nm = document.createElement('span');
        nm.className = 'pkg-name';
        nm.textContent = s.title;
        const info = document.createElement('span');
        info.style.cssText = 'color:var(--fg-dim);font-size:11.5px;margin-left:auto;';
        info.textContent = `${s.messages.length} 条 · ${new Date(s.updatedAt).toLocaleString()}`;
        row.append(nm, info);
        row.addEventListener('click', () => {
          aiSessionId = s.id;
          aiPanel.setMessages(s.messages);
          close();
        });
        body.appendChild(row);
      }
      const foot = document.createElement('div');
      foot.className = 'm-foot';
      const btnClose = document.createElement('button');
      btnClose.className = 'mbtn primary';
      btnClose.textContent = '关闭';
      btnClose.addEventListener('click', () => close());
      foot.appendChild(btnClose);
      body.appendChild(foot);
    },
    '会话按工程区存储于 工程\\.foundry\\sessions.json',
  );
}

// AI 提供商管理:列表 + 添加/编辑表单(OpenAI 兼容;Key 存本地 settings.json)
function aiProvidersModal(): Promise<unknown> {
  return showCustomModal('管理 AI 提供商', (body, close) => {
    // ---- 分区 1:自定义提供商 ----
    const sec1 = document.createElement('div');
    sec1.className = 'm-section';
    const sec1Title = document.createElement('div');
    sec1Title.className = 'm-sec-title';
    sec1Title.textContent = '自定义提供商';
    const sec1Hint = document.createElement('div');
    sec1Hint.className = 'm-sec-hint';
    sec1Hint.textContent = 'OpenAI 兼容端点;不配置时默认使用玄铁官方通道';
    sec1.append(sec1Title, sec1Hint);

    const listEl = document.createElement('div');
    listEl.className = 'pkg-list';
    sec1.appendChild(listEl);

    let editing: string | null = null; // 正在编辑的原名称(null = 添加模式)
    const form = document.createElement('div');
    form.className = 'm-section-form';

    const inName = document.createElement('input');
    inName.type = 'text';
    inName.placeholder = '如:DeepSeek';
    const inBase = document.createElement('input');
    inBase.type = 'text';
    inBase.placeholder = '如 https://api.deepseek.com/v1';
    const inKey = document.createElement('input');
    inKey.type = 'password';
    inKey.placeholder = '本地模型可留空';
    const inModel = document.createElement('input');
    inModel.type = 'text';
    inModel.placeholder = '如 deepseek-chat';
    const mkField = (label: string, input: HTMLInputElement): void => {
      const r = document.createElement('div');
      r.className = 'mrow';
      r.appendChild(document.createElement('label')).textContent = label;
      r.appendChild(input);
      form.appendChild(r);
    };
    mkField('名称', inName);
    mkField('接口地址(OpenAI 兼容,含 /v1)', inBase);
    mkField('API Key', inKey);
    mkField('模型名', inModel);
    // 上下文配置(压缩阈值依据):留空/0 = IDE 用默认阈值(90K)触发自动压缩
    const inCtx = document.createElement('input');
    inCtx.type = 'number';
    inCtx.min = '0';
    inCtx.placeholder = '如 128000(留空 = 默认)';
    const inOut = document.createElement('input');
    inOut.type = 'number';
    inOut.min = '0';
    inOut.placeholder = '如 8192(留空 = 默认)';
    mkField('输入上限(上下文窗口,token;决定何时自动压缩)', inCtx);
    mkField('输出上限(max tokens)', inOut);
    // 多模态能力(用户自报;发送图片/视频前据此校验)
    const mkCheck = (label: string): HTMLInputElement => {
      const r = document.createElement('div');
      r.className = 'mrow';
      const lab = document.createElement('label');
      lab.className = 'checkline';
      const cb = document.createElement('input');
      cb.type = 'checkbox';
      const span = document.createElement('span');
      span.textContent = label;
      lab.append(cb, span);
      r.appendChild(lab);
      form.appendChild(r);
      return cb;
    };
    const cbVision = mkCheck('支持图片输入(多模态)');
    const cbVideo = mkCheck('支持视频输入(多模态)');
    const msg = document.createElement('div');
    msg.className = 'm-msg';
    const btnSave = document.createElement('button');
    btnSave.className = 'mbtn';
    btnSave.textContent = '保存提供商';
    btnSave.addEventListener('click', () => {
      msg.textContent = '';
      const name = inName.value.trim();
      const baseUrl = inBase.value.trim();
      const model = inModel.value.trim();
      if (!name || !baseUrl || !model) {
        msg.textContent = '名称、接口地址、模型名必填';
        return;
      }
      const num = (v: string): number => {
        const n = Math.floor(Number(v));
        return Number.isFinite(n) && n > 0 ? n : 0;
      };
      const ai = getSettings().ai;
      const provider: AiProvider = {
        name,
        baseUrl,
        apiKey: inKey.value.trim(),
        model,
        supportsVision: cbVision.checked,
        supportsVideo: cbVideo.checked,
        contextWindow: num(inCtx.value),
        maxOutput: num(inOut.value),
      };
      const providers = ai.providers.filter((x) => x.name !== (editing ?? name));
      providers.push(provider);
      const active = ai.active === editing ? name : ai.active;
      void saveSettings({ ...getSettings(), ai: { ...getSettings().ai, providers, active } })
        .then(() => {
          aiPanel.refreshModelLabel();
          editing = null;
          refreshList();
          inName.value = inBase.value = inKey.value = inModel.value = '';
          inCtx.value = inOut.value = '';
          cbVision.checked = false;
          cbVideo.checked = false;
        })
        .catch((err: unknown) => {
          msg.textContent = String(err);
        });
    });
    const formFoot = document.createElement('div');
    formFoot.className = 'm-form-foot';
    formFoot.append(msg, btnSave);
    form.appendChild(formFoot);

    const refreshList = (): void => {
      listEl.innerHTML = '';
      const ai = getSettings().ai;
      if (ai.providers.length === 0) {
        const empty = document.createElement('div');
        empty.className = 'pkg-empty';
        empty.textContent = '暂无自定义提供商(默认使用玄铁官方)';
        listEl.appendChild(empty);
      }
      for (const p of ai.providers) {
        const row = document.createElement('div');
        row.className = 'pkg-row';
        const nm = document.createElement('span');
        nm.className = 'pkg-name';
        nm.textContent = p.name;
        const info = document.createElement('span');
        info.className = 'pkg-info';
        const ctxInfo =
          p.contextWindow && p.contextWindow > 0
            ? ` · 上下文 ${p.contextWindow}${p.maxOutput && p.maxOutput > 0 ? '/' + p.maxOutput : ''}`
            : '';
        info.textContent = `${p.model} · ${p.baseUrl}${ctxInfo}`;
        const btnEdit = document.createElement('button');
        btnEdit.className = 'mbtn mbtn-sm';
        btnEdit.textContent = '编辑';
        btnEdit.addEventListener('click', () => {
          editing = p.name;
          inName.value = p.name;
          inBase.value = p.baseUrl;
          inKey.value = p.apiKey;
          inModel.value = p.model;
          cbVision.checked = p.supportsVision === true;
          cbVideo.checked = p.supportsVideo === true;
          inCtx.value = p.contextWindow && p.contextWindow > 0 ? String(p.contextWindow) : '';
          inOut.value = p.maxOutput && p.maxOutput > 0 ? String(p.maxOutput) : '';
        });
        const btnDel = document.createElement('button');
        btnDel.className = 'mbtn mbtn-sm';
        btnDel.textContent = '删除';
        btnDel.addEventListener('click', () => {
          void confirmBox('删除提供商', `删除「${p.name}」?`).then((ok) => {
            if (!ok) return;
            const aiNow = getSettings().ai;
            const providers = aiNow.providers.filter((x) => x.name !== p.name);
            const active = aiNow.active === p.name ? '玄铁官方' : aiNow.active;
            void saveSettings({ ...getSettings(), ai: { ...getSettings().ai, providers, active } }).then(() => {
              aiPanel.refreshModelLabel();
              refreshList();
            });
          });
        });
        row.append(nm, info, btnEdit, btnDel);
        listEl.appendChild(row);
      }
    };
    refreshList();
    sec1.appendChild(form);

    // ---- 分区 2:Shell 指令白名单 ----
    const sec2 = document.createElement('div');
    sec2.className = 'm-section';
    const sec2Title = document.createElement('div');
    sec2Title.className = 'm-sec-title';
    sec2Title.textContent = 'Shell 指令白名单';
    const sec2Hint = document.createElement('div');
    sec2Hint.className = 'm-sec-hint';
    sec2Hint.textContent = 'Agent 的 run_command 命中命令首 token 即免审批(如 dir / xtc / git)';
    sec2.append(sec2Title, sec2Hint);

    const wlList = document.createElement('div');
    wlList.className = 'pkg-list';
    const wlMsg = document.createElement('div');
    wlMsg.className = 'm-msg';
    const wlInput = document.createElement('input');
    wlInput.type = 'text';
    wlInput.placeholder = '输入命令首 token,如 dir';
    const btnWlAdd = document.createElement('button');
    btnWlAdd.className = 'mbtn';
    btnWlAdd.textContent = '添加';
    const wlInputRow = document.createElement('div');
    wlInputRow.className = 'mrow';
    wlInputRow.appendChild(document.createElement('label')).textContent = '添加白名单指令';
    const wlLine = document.createElement('div');
    wlLine.className = 'rowline';
    wlLine.append(wlInput, btnWlAdd);
    wlInputRow.appendChild(wlLine);

    const refreshWhitelist = (): void => {
      wlList.innerHTML = '';
      const list = getSettings().ai.cmdWhitelist ?? [];
      if (list.length === 0) {
        const empty = document.createElement('div');
        empty.className = 'pkg-empty';
        empty.textContent = '白名单为空(一切命令都需逐次批准)';
        wlList.appendChild(empty);
      }
      for (const token of list) {
        const row = document.createElement('div');
        row.className = 'pkg-row';
        const nm = document.createElement('span');
        nm.className = 'pkg-name pkg-mono';
        nm.textContent = token;
        const btnDel = document.createElement('button');
        btnDel.className = 'ibtn';
        btnDel.title = `删除 ${token}`;
        btnDel.innerHTML = '<i class="codicon codicon-close"></i>';
        btnDel.addEventListener('click', () => {
          saveWhitelist((getSettings().ai.cmdWhitelist ?? []).filter((w) => w !== token));
        });
        row.append(nm, btnDel);
        wlList.appendChild(row);
      }
    };
    const saveWhitelist = (list: string[]): void => {
      void saveSettings({ ...getSettings(), ai: { ...getSettings().ai, cmdWhitelist: list } })
        .then(() => refreshWhitelist())
        .catch((err: unknown) => {
          wlMsg.textContent = String(err);
        });
    };
    btnWlAdd.addEventListener('click', () => {
      wlMsg.textContent = '';
      const token = wlInput.value.trim().split(/\s+/)[0] ?? '';
      if (!token) {
        wlMsg.textContent = '请输入命令首 token';
        return;
      }
      const list = getSettings().ai.cmdWhitelist ?? [];
      if (list.some((w) => w.toLowerCase() === token.toLowerCase())) {
        wlMsg.textContent = `「${token}」已在白名单`;
        return;
      }
      wlInput.value = '';
      saveWhitelist([...list, token]);
    });
    wlInput.addEventListener('keydown', (e) => {
      if (e.key === 'Enter') btnWlAdd.click();
    });
    refreshWhitelist();
    sec2.append(wlList, wlInputRow, wlMsg);

    // ---- 分区 3:AI 文件访问范围(三态) ----
    const sec3 = document.createElement('div');
    sec3.className = 'm-section';
    const sec3Title = document.createElement('div');
    sec3Title.className = 'm-sec-title';
    sec3Title.textContent = 'AI 文件访问范围';
    const sec3Hint = document.createElement('div');
    sec3Hint.className = 'm-sec-hint';
    sec3Hint.textContent = '控制 Agent 读写工程目录(与文档/官方库白名单)之外的文件';
    const selFs = document.createElement('select');
    selFs.className = 'm-select';
    const fsOpts: Array<{ v: 'deny' | 'ask' | 'allow'; label: string }> = [
      { v: 'deny', label: '禁止:越界直接拒绝,不询问(默认)' },
      { v: 'ask', label: '询问:越界时弹审批卡片,由你决定是否放行' },
      { v: 'allow', label: '允许:自由访问电脑任意路径(高风险,慎用)' },
    ];
    for (const o of fsOpts) {
      const opt = document.createElement('option');
      opt.value = o.v;
      opt.textContent = o.label;
      if ((getSettings().ai.fsAccess ?? 'deny') === o.v) opt.selected = true;
      selFs.appendChild(opt);
    }
    selFs.addEventListener('change', () => {
      void saveSettings({ ...getSettings(), ai: { ...getSettings().ai, fsAccess: selFs.value as 'deny' | 'ask' | 'allow' } });
    });
    sec3.append(sec3Title, sec3Hint, selFs);

    body.append(sec1, sec2, sec3);
    const foot = document.createElement('div');
    foot.className = 'm-foot';
    const btnClose = document.createElement('button');
    btnClose.className = 'mbtn primary';
    btnClose.textContent = '完成';
    btnClose.addEventListener('click', () => close());
    foot.appendChild(btnClose);
    body.appendChild(foot);
  }, '官方通道无需配置;自定义提供商与 Agent 白名单在此管理', true);
}

lsp.onStatus(updateLspStatus);
attachLspFeatures(lsp, editor, {
  openAt: (p, line, column) => {
    openEditorFile(p, { line, column });
  },
  openMethodDocs: (name) => {
    void openDocsWindow(`method:${name}`).catch((err: unknown) => showToast(`打开 API 文档书失败: ${String(err)}`, 'err'));
  },
  ignoreWarningProject: (code) => { void ignoreWarningForProject(code); },
  onDiagnostics: (p, diags) => {
    problems.update(p, diags);
    renderProblemsBadge();
  },
});

// 中文输入法自动切换(字符串内中文 / 代码区英文)
initImeAutoSwitch(editor);

// ---- 云连接状态(未连接:状态栏红字 + AI dock 遮罩) ----
type CloudState = 'unknown' | 'ok' | 'offline';
let cloudState: CloudState = 'unknown';

function setCloudState(st: CloudState): void {
  cloudState = st;
  const item = byId('sb-cloud');
  item.style.display = st === 'offline' ? '' : 'none';
  if (st !== 'offline') setAiMask(null);
  updateAiGate();
}

async function checkCloud(): Promise<boolean> {
  const base = getSettings().account.baseUrl.replace(/\/+$/, '');
  if (!base) return false;
  try {
    const r = await backend.httpJson('GET', base + '/api/ai/config', null, undefined, undefined, 8);
    const j = JSON.parse(r.body) as { ok?: boolean };
    return j.ok === true;
  } catch {
    return false;
  }
}

async function runCloudCheck(notifyOnOk: boolean): Promise<boolean> {
  const ok = await checkCloud();
  setCloudState(ok ? 'ok' : 'offline');
  if (ok && notifyOnOk) showToast('已连接玄铁服务器', 'ok');
  return ok;
}

async function reconnectFlow(): Promise<void> {
  setAiMask('connecting', 0);
  for (let i = 1; i <= 10; i++) {
    setAiMask('connecting', i);
    if (await checkCloud()) {
      setCloudState('ok');
      showToast('已重新连接玄铁服务器', 'ok');
      return;
    }
  }
  setAiMask('offline-failed', 0);
}

// AI dock 遮罩:离线 > 未登录 > 无
function updateAiGate(): void {
  if (!aiDockOpen) return;
  if (cloudState === 'offline') {
    setAiMask('offline', 0);
    return;
  }
  const acc = getSettings().account;
  if (!acc.username || !acc.cookie) {
    setAiMask('nologin', 0);
    return;
  }
  setAiMask(null);
}

function setAiMask(
  mode: 'offline' | 'connecting' | 'nologin' | 'offline-failed' | null,
  attempt = 0,
): void {
  const mask = byId('ai-mask');
  const text = byId('ai-mask-text');
  const btn = byId('ai-mask-btn');
  const gated = mode !== null;
  if (gated) L.aiInput.blur();
  L.aiInput.disabled = gated;
  (L.btnAiSend as HTMLButtonElement).disabled = gated;
  if (mode === null) {
    mask.style.display = 'none';
    return;
  }
  mask.style.display = 'flex';
  const icon = byId('ai-mask-icon');
  icon.style.display = mode === 'nologin' ? '' : 'none';
  btn.style.display = 'none';
  text.className = '';
  if (mode === 'offline') {
    text.textContent = '未连接服务端，无法使用';
    text.style.color = '#fff';
    btn.style.display = '';
    btn.textContent = '重新连接';
  } else if (mode === 'connecting') {
    text.textContent = `连接中…(第 ${attempt}/10 次)`;
    text.style.color = '#fff';
  } else if (mode === 'offline-failed') {
    text.textContent = '无法连接服务端';
    text.style.color = '#fff';
    btn.style.display = '';
    btn.textContent = '重新连接';
  } else if (mode === 'nologin') {
    text.textContent = '登录玄铁账户后即可使用智器对话';
    text.style.color = '#fff';
    btn.style.display = '';
    btn.textContent = '登录';
  }
}

// ---- 构建徽标(三态:running 黄呼吸灯 / success 绿点[点开隐藏] / failed 红底白叹号)与问题计数 ----
type BuildBadgeState = 'idle' | 'running' | 'success' | 'failed';
let buildBadge: BuildBadgeState = 'idle';

function renderBuildBadge(): void {
  const b = L.badgeBuild;
  if (buildBadge === 'idle') {
    b.style.display = 'none';
    return;
  }
  b.style.display = 'inline-flex';
  b.className = 'badge dot ' + (buildBadge === 'running' ? 'run' : buildBadge === 'success' ? 'ok' : 'fail');
}

function renderProblemsBadge(): void {
  const b = L.badgeProblems;
  const n = problems.count();
  if (n <= 0) {
    b.style.display = 'none';
    return;
  }
  b.style.display = 'inline-flex';
  // 全是警告用黄底,含错误才用红底(用户要求:警告级不刺眼)
  b.className = 'badge count' + (problems.errorCount() > 0 ? '' : ' warn');
  b.textContent = n > 9 ? '9+' : String(n);
}

editor.onDidChangeCursorPosition((e) => {
  sbCursor.textContent = `Ln ${e.position.lineNumber}, Col ${e.position.column}`;
});

const fileTree = new FileTree(L.treeHost, {
  openFile: (p, preview) => openEditorFile(p, undefined, preview),
  onContext: (e, node) => showTreeMenu(e, node),
});

function byId(id: string): HTMLElement {
  const el = document.getElementById(id);
  if (!el) throw new Error(`缺元素 #${id}`);
  return el;
}

let lspStatus: LspStatus = 'disconnected';
let lspRestarting = false;

function updateLspStatus(s: LspStatus, detail: string): void {
  lspStatus = s;
  const label = s === 'connected' ? 'LSP 已连接' : s === 'connecting' ? 'LSP 连接中' : 'LSP 未连接';
  const dotCls = s === 'connected' ? 'ok' : s === 'connecting' ? 'pending' : 'bad';
  sbLsp.innerHTML = `<span class="dot ${dotCls}"></span>`;
  sbLsp.appendChild(document.createTextNode(label));
  sbLsp.title = (detail ? detail + '\n' : '') + '双击重启 LSP';
  sbLsp.classList.toggle('busy', lspRestarting);
}

/** 点击状态栏 LSP 项:重启 LSP(停旧进程 → 重新解析服务器/xtc → 给已打开文档补 didOpen)。 */
async function restartLsp(): Promise<void> {
  if (lspRestarting) return;
  if (lspStatus === 'connecting') {
    showToast('LSP 正在连接,请稍候', '');
    return;
  }
  lspRestarting = true;
  sbLsp.classList.add('busy');
  showToast('正在重启 LSP…', '');
  try {
    await startLsp();
    if (lsp.connected) showToast('LSP 已重启', 'ok');
  } catch (err) {
    updateLspStatus('disconnected', String(err));
    showToast(`LSP 重启失败: ${String(err)}`, 'err');
  } finally {
    lspRestarting = false;
    sbLsp.classList.remove('busy');
  }
}

function setBottomTab(which: 'term' | 'output' | 'build' | 'problems'): void {
  L.btabTerm.classList.toggle('active', which === 'term');
  L.btabOutput.classList.toggle('active', which === 'output');
  L.btabBuild.classList.toggle('active', which === 'build');
  L.btabProblems.classList.toggle('active', which === 'problems');
  L.termHost.style.display = which === 'term' ? 'block' : 'none';
  L.outputHost.classList.toggle('active', which === 'output');
  L.buildHost.classList.toggle('active', which === 'build');
  L.problemsHost.classList.toggle('active', which === 'problems');
}

function setBottomVisible(visible: boolean): void {
  L.bottomPanel.classList.toggle('hidden', !visible);
  L.bottomSplit.style.display = visible ? '' : 'none';
}

async function startLsp(): Promise<void> {
  await lsp.stop();
  const server = await resolveLspServer(workspace);
  if (!server) {
    const detail = `未找到 ${'xt_lsp' + (isWin ? '.exe' : '')}:设置 → PATH → 工作区 lsp/ → xtc 同目录/上两级 全部落空`;
    updateLspStatus('disconnected', detail);
    showToast(detail + '。可在设置里手工指定。', 'err');
    return;
  }
  const xtc = await resolveXtc();
  try {
    await lsp.start(server, workspace, xtc ?? '');
  } catch (err) {
    updateLspStatus('disconnected', String(err));
    showToast(`LSP 启动失败: ${String(err)}`, 'err');
    return;
  }
  // 重连/晚连接场景:已打开的文档补发 didOpen,否则它们永远收不到补全与诊断
  for (const p of tabs.getAllPaths()) {
    if (!isXtPath(p)) continue;
    const text = tabs.getText(p);
    if (text !== null) lsp.didOpen(p, text);
  }
}

sbLsp.addEventListener('dblclick', () => { void restartLsp(); });
sbLsp.addEventListener('keydown', (ev) => {
  if (ev.key === 'Enter' || ev.key === ' ') {
    ev.preventDefault();
    void restartLsp();
  }
});

// ---- 工作区标签会话(localStorage;按工作区隔离) ----
interface WorkspaceSessionState {
  tabs: string[];
  active: string | null;
  preview: string | null;
}
const SESSION_KEY = 'xuantie.workspaceSessions.v1';
let restoringSession = false;

function readWorkspaceSessions(): Record<string, WorkspaceSessionState> {
  try {
    const raw = localStorage.getItem(SESSION_KEY);
    if (!raw) return {};
    const v = JSON.parse(raw) as unknown;
    return v && typeof v === 'object' ? (v as Record<string, WorkspaceSessionState>) : {};
  } catch {
    return {};
  }
}

function pathUnderWorkspace(p: string): boolean {
  if (!workspace) return false;
  const root = workspace.replace(/[\\/]+$/, '').toLowerCase();
  const norm = p.replace(/\\/g, '/').toLowerCase();
  const rootNorm = root.replace(/\\/g, '/');
  return norm === rootNorm || norm.startsWith(rootNorm + '/');
}

function saveWorkspaceSession(): void {
  if (!workspace || restoringSession || newWindowMode) return;
  try {
    const state = tabs.getSessionState();
    const openPaths = state.tabs.filter(pathUnderWorkspace);
    const sessions = readWorkspaceSessions();
    if (openPaths.length === 0) {
      delete sessions[workspace];
    } else {
      sessions[workspace] = {
        tabs: openPaths,
        active: state.active && openPaths.includes(state.active) ? state.active : null,
        preview: state.preview && openPaths.includes(state.preview) ? state.preview : null,
      };
    }
    localStorage.setItem(SESSION_KEY, JSON.stringify(sessions));
  } catch {
    // localStorage 不可用/配额满:会话恢复退化为无,不影响编辑
  }
}

/** 打开工程后恢复该工作区上次的标签;只恢复仍能读取的普通文件。 */
async function restoreWorkspaceSession(): Promise<void> {
  if (!workspace || newWindowMode) return;
  const saved = readWorkspaceSessions()[workspace];
  if (!saved || saved.tabs.length === 0) return;
  restoringSession = true;
  try {
    const preview = saved.preview;
    for (const p of saved.tabs) {
      if (p === preview || tabs.isOpen(p) || isBinaryEditorPath(p)) continue;
      try {
        await tabs.openFile(p);
      } catch {
        // 文件已删除/不可读:跳过,不阻塞其余标签
      }
    }
    if (preview && !tabs.isOpen(preview) && !isBinaryEditorPath(preview)) {
      try {
        await tabs.openFile(preview, undefined, true);
      } catch {
        // 同上
      }
    }
    if (saved.active && tabs.isOpen(saved.active)) tabs.activate(saved.active);
  } finally {
    restoringSession = false;
    saveWorkspaceSession();
  }
}

/** 把警告码写入工程根 玄铁.配置.toml 的「忽略警告」,并让 LSP 立即重发诊断。 */
async function ignoreWarningForProject(code: string): Promise<void> {
  if (!workspace) {
    showToast('请先打开工程后再应用忽略警告', 'err');
    return;
  }
  const cfgPath = backend.joinPath(workspace, '玄铁.配置.toml');
  let text = '';
  try {
    text = (await backend.fsReadFile(cfgPath)).text;
  } catch {
    text = '';
  }
  const lines = text.split(/\r?\n/);
  let found = false;
  for (let i = 0; i < lines.length; i++) {
    const m = /^(\s*忽略警告\s*=\s*)\[(.*?)\](\s*(?:#.*)?)$/.exec(lines[i]);
    if (!m) continue;
    const items = m[2]
      .split(',')
      .map((s) => s.trim())
      .filter(Boolean);
    if (!items.some((it) => it.replace(/^["']|["']$/g, '') === code)) items.push(`"${code}"`);
    lines[i] = `${m[1]}[${items.join(', ')}]${m[3] ?? ''}`;
    found = true;
    break;
  }
  const next = found
    ? lines.join('\n')
    : (text.trim() ? text.replace(/\s*$/, '') + '\n' : '') + `忽略警告 = ["${code}"]\n`;
  try {
    await backend.fsWriteFile(cfgPath, next);
    lsp.didChangeWatchedFiles([cfgPath]);
    showToast(`已加入项目忽略警告:${code}`, 'ok');
  } catch (err) {
    showToast(`写入工程配置失败: ${String(err)}`, 'err');
  }
}

async function reloadTree(silent = false): Promise<void> {
  if (!workspace) return;
  try {
    fileTree.setTree(await backend.fsListTree(workspace), workspace);
  } catch (err) {
    if (!silent) showToast(`刷新文件树失败: ${String(err)}`, 'err');
  }
}

/** 外部改动询问:确定=从磁盘重新加载(丢弃未保存编辑);取消=保留当前内容。 */
async function askExternalReload(path: string, dirty: boolean): Promise<boolean> {
  return (
    (await showCustomModal('文件已被修改', (body, close) => {
      const line = document.createElement('div');
      line.textContent = `文件「${basename(path)}」在磁盘上已被其他程序修改。`;
      body.appendChild(line);
      const hint = document.createElement('div');
      hint.className = 'm-subtitle';
      hint.textContent = dirty
        ? '当前文件有未保存修改;重新加载会丢弃这些修改。'
        : '是否从磁盘重新加载该文件?';
      body.appendChild(hint);
      const foot = document.createElement('div');
      foot.className = 'm-foot';
      const keep = document.createElement('button');
      keep.className = 'mbtn';
      keep.textContent = '保留当前内容';
      keep.addEventListener('click', () => close('keep'));
      const reload = document.createElement('button');
      reload.className = 'mbtn primary';
      reload.textContent = '重新加载';
      reload.addEventListener('click', () => close('reload'));
      foot.append(keep, reload);
      body.appendChild(foot);
    })) === 'reload'
  );
}

let externalCheckBusy = false;

/** 窗口从后台回到前台:静默刷新目录树;已打开文件有外部改动则逐个询问重载。 */
async function checkExternalChangesOnFocus(): Promise<void> {
  if (externalCheckBusy) return;
  externalCheckBusy = true;
  try {
    const changed: { path: string; diskText: string }[] = [];
    for (const p of tabs.getAllPaths()) {
      const saved = tabs.getSavedText(p);
      if (saved === null) continue;
      let disk: string;
      try {
        disk = (await backend.fsReadFile(p)).text;
      } catch {
        continue; // 被删除/暂时不可读:交给目录树刷新反映,不弹重载窗
      }
      if (disk === saved) {
        externalDeclined.delete(p);
        continue;
      }
      if (externalDeclined.get(p) === disk) continue;
      changed.push({ path: p, diskText: disk });
    }
    // 只有目录里的未打开文件变化时,这里静默刷新,不打扰用户
    await reloadTree(true);
    for (const c of changed) {
      if (!tabs.isOpen(c.path)) continue;
      const reload = await askExternalReload(c.path, tabs.isDirty(c.path));
      if (reload) {
        try {
          await tabs.reloadFromDisk(c.path);
          externalDeclined.delete(c.path);
          showToast(`已重新加载 ${basename(c.path)}`, 'ok');
        } catch (err) {
          showToast(`重新加载失败: ${String(err)}`, 'err');
        }
      } else {
        externalDeclined.set(c.path, c.diskText);
      }
    }
  } finally {
    externalCheckBusy = false;
  }
}

let mainWindowWasBlurred = false;
void getCurrentWindow().onFocusChanged(({ payload: focused }) => {
  if (!focused) {
    mainWindowWasBlurred = true;
    return;
  }
  if (!mainWindowWasBlurred) return;
  mainWindowWasBlurred = false;
  void checkExternalChangesOnFocus();
});

async function openWorkspace(dir: string): Promise<void> {
  // 切工程前:旧工程标签会话先落盘
  saveWorkspaceSession();
  // 切工程前:旧工程会话落盘,会话指针重置(会话按工程区隔离)
  try {
    const old = aiPanel.getMessages();
    if (old.length > 0) await persistAiConversation(old);
  } catch {
    // 保存失败不阻塞打开
  }
  aiSessionId = null;
  aiPanel.clear();  try {
    fileTree.setTree(await backend.fsListTree(dir), dir);
  } catch (err) {
    showToast(`读取目录失败: ${String(err)}`, 'err');
    return;
  }
  workspace = dir;
  entryFile = '';
  try {
    const cfg = (await backend.fsReadFile(backend.joinPath(dir, '玄铁.配置.toml'))).text;
    const m = /入口\s*=\s*"([^"]+)"/.exec(cfg);
    if (m) entryFile = m[1];
  } catch {
    // 无 玄铁.配置.toml:按普通文件夹编辑,不算错误
  }
  L.welcome.classList.add('hidden');
  L.sidebarTitle.textContent = basename(dir);
  sbProject.textContent = entryFile ? `${basename(dir)} · 入口 ${entryFile}` : basename(dir);
  await startLsp();
  // 恢复上次该工作区打开的标签(含预览标签);新窗口模式不恢复
  await restoreWorkspaceSession();
  // 打开工程即后台跑玄铁环境自检(不阻塞后续流程;结果注入 AI 快照)
  void startPreflight();
  const s = getSettings();
  // 最近工程:最近在前、去重、上限 10(与 lastWorkspace 合并一次保存)
  const recents = [dir, ...(s.recentWorkspaces ?? []).filter((p) => p !== dir)].slice(0, 10);
  const recentsChanged = JSON.stringify(recents) !== JSON.stringify(s.recentWorkspaces ?? []);
  if (s.lastWorkspace !== dir || recentsChanged) {
    try {
      await saveSettings({ ...s, lastWorkspace: dir, recentWorkspaces: recents });
    } catch {
      // 设置写失败不阻塞主流程
    }
  }
  await term.ensureMain(dir);
  // 恢复该工程最近一次 AI 会话(上次关 IDE 时的对话)
  try {
    const sessions = await loadAiSessions();
    if (sessions.length > 0) {
      const last = sessions[0];
      aiSessionId = last.id;
      aiPanel.setMessages(last.messages);
    }
  } catch (err) {
    console.error('AI 会话恢复失败', err);
  }
}

async function pickDir(title: string): Promise<string | null> {
  const r = await pickDialog({ directory: true, title });
  return typeof r === 'string' ? r : null;
}

async function pickFile(title: string): Promise<string | null> {
  const r = await pickDialog({ multiple: false, title });
  return typeof r === 'string' ? r : null;
}

// ---- 文件树右键(node 为 null = 空白区域,对工程根操作) ----
function showTreeMenu(e: MouseEvent, node: FileNode | null): void {
  if (!node) {
    const items: ContextMenuEntry[] = [
      { label: '新建文件', action: () => void newFileIn(workspace) },
      { label: '新建文件夹', action: () => void newDirIn(workspace) },
      CONTEXT_SEP,
      { label: '刷新', action: () => void reloadTree() },
    ];
    showContextMenu(e.clientX, e.clientY, items);
    return;
  }
  const items: ContextMenuEntry[] = [];
  if (!node.isDir && isRunnableFile(node.path)) {
    items.push({
      label: '运行',
      action: () => {
        void runner.runExecutable(node.path).catch((err: unknown) => showToast(`运行失败: ${String(err)}`, 'err'));
      },
    });
    items.push(CONTEXT_SEP);
  }
  if (node.isDir) {
    items.push({ label: '新建文件', action: () => void newFileIn(node.path) });
    items.push({ label: '新建文件夹', action: () => void newDirIn(node.path) });
    items.push(CONTEXT_SEP);
  }
  items.push({
    label: '复制相对路径',
    action: () => {
      void copyText(relativeTo(workspace, node.path)).then((ok) => {
        showToast(ok ? '已复制相对路径' : '复制失败', ok ? 'ok' : 'err');
      });
    },
  });
  items.push({
    label: '复制完整路径',
    action: () => {
      void copyText(node.path).then((ok) => {
        showToast(ok ? '已复制完整路径' : '复制失败', ok ? 'ok' : 'err');
      });
    },
  });
  items.push(CONTEXT_SEP);
  // 多选(ctrl/shift/框选)后的批量添加;单选即该项
  const sel = fileTree.selectedEntries();
  if (sel.length > 1) {
    items.push({
      label: `添加 ${sel.length} 项到对话`,
      action: () => {
        setAiDock(true);
        for (const ent of sel) aiPanel.addRef({ kind: 'path', path: ent.path, text: ent.isDir ? '(目录)' : '' });
      },
    });
  } else {
    items.push({
      label: '添加到对话',
      action: () => {
        setAiDock(true);
        aiPanel.addRef({ kind: 'path', path: node.path, text: node.isDir ? '(目录)' : '' });
      },
    });
  }
  items.push(CONTEXT_SEP);
  items.push({ label: '重命名', action: () => void renameNode(node) });
  // 多选(ctrl/shift/框选)后批量删除;单选即该项
  const 删除目标 = sel.length > 1 ? sel.map((s) => s.path) : [node.path];
  items.push({
    label: sel.length > 1 ? `删除 ${sel.length} 项` : '删除',
    danger: true,
    action: () => void deleteNodes(删除目标),
  });
  showContextMenu(e.clientX, e.clientY, items);
}

// ---- 编辑器标签右键 ----
function showTabMenu(path: string, x: number, y: number): void {
  const order = tabs.getAllPaths();
  const idx = order.indexOf(path);
  const savedCount = order.filter((p) => !tabs.isDirty(p)).length;
  const items: ContextMenuEntry[] = [
    { label: '关闭', action: () => void tabs.close(path) },
    { label: '关闭其他', disabled: order.length <= 1, action: () => void tabs.closeOthers(path) },
    { label: '关闭右侧标签页', disabled: idx < 0 || idx >= order.length - 1, action: () => void tabs.closeRight(path) },
    { label: '关闭已保存', disabled: savedCount === 0, action: () => void tabs.closeSaved() },
    { label: '全部关闭', action: () => void tabs.closeAll() },
    CONTEXT_SEP,
    {
      label: '复制路径',
      action: () => {
        void copyText(path).then((ok) => showToast(ok ? '已复制路径' : '复制失败', ok ? 'ok' : 'err'));
      },
    },
  ];
  if (workspace) {
    items.push({
      label: '复制相对路径',
      action: () => {
        void copyText(relativeTo(workspace, path)).then((ok) => showToast(ok ? '已复制相对路径' : '复制失败', ok ? 'ok' : 'err'));
      },
    });
  }
  items.push(CONTEXT_SEP);
  if (tabs.isPreview(path)) {
    items.push({ label: '固定标签页', action: () => tabs.pinTab(path) });
  }
  items.push({
    label: '将文件添加到对话',
    action: () => {
      setAiDock(true);
      aiPanel.addRef({ kind: 'path', path, text: '' });
    },
  });
  items.push(CONTEXT_SEP);
  if (workspace) {
    items.push({ label: '在文件树中显示', action: () => fileTree.revealPath(path) });
  }
  items.push({
    label: '在系统资源管理器中显示',
    action: () => {
      void revealItemInDir(path).catch((err: unknown) => showToast(`显示文件失败: ${String(err)}`, 'err'));
    },
  });
  showContextMenu(x, y, items);
}

async function newFileIn(dir: string): Promise<void> {
  const name = await promptText('新建文件', `位置:${dir}`, '新文件.xt');
  if (!name) return;
  const path = backend.joinPath(dir, name);
  try {
    if (await backend.fsExists(path)) {
      showToast('同名文件已存在', 'err');
      return;
    }
    await backend.fsCreateFile(path, '');
    await reloadTree();
    if (name.toLowerCase().endsWith('.xt')) await tabs.openFile(path);
  } catch (err) {
    showToast(`创建失败: ${String(err)}`, 'err');
  }
}

async function newDirIn(dir: string): Promise<void> {
  const name = await promptText('新建文件夹', `位置:${dir}`, '新文件夹');
  if (!name) return;
  try {
    const path = backend.joinPath(dir, name);
    if (await backend.fsExists(path)) {
      showToast('同名文件夹已存在', 'err');
      return;
    }
    await backend.fsCreateDir(path);
    await reloadTree();
  } catch (err) {
    showToast(`创建失败: ${String(err)}`, 'err');
  }
}

async function renameNode(node: FileNode): Promise<void> {
  const newName = await promptText('重命名', '新名称', node.name);
  if (!newName || newName === node.name) return;
  const from = node.path;
  const to = backend.joinPath(dirname(from), newName);
  try {
    if (await backend.fsExists(to)) {
      showToast('目标名已存在', 'err');
      return;
    }
    // 先改磁盘,再迁移标签页 —— 不再 close() 已打开的文件(那会弹"是否保存"并丢缓冲区)。
    // 目录改名时,其下已打开的文件路径一起跟着换。
    await backend.fsRename(from, to);
    const sep = from.includes('\\') ? '\\' : '/';
    const moves: Array<[string, string]> = [];
    for (const p of tabs.getAllPaths()) {
      if (p === from) moves.push([p, to]);
      else if (p.startsWith(from + sep)) moves.push([p, to + sep + p.slice(from.length + 1)]);
    }
    for (const [oldPath, newPath] of moves) tabs.renamePath(oldPath, newPath);
    await reloadTree();
    if (moves.length > 0) showToast(`已改名:${newName}`, 'ok');
  } catch (err) {
    showToast(`重命名失败: ${String(err)}`, 'err');
  }
}

/** 删除(批量):选中集合先收缩到"顶层"(父目录也在集合里则跳过其子项),一次确认、一次刷新 */
async function deleteNodes(paths: string[]): Promise<void> {
  if (paths.length === 0) return;
  const 顶层 = paths.filter((p) => !paths.some((q) => q !== p && (p.startsWith(q + '\\') || p.startsWith(q + '/'))));
  const ok = await confirmBox(
    '删除',
    顶层.length === 1 ? `确定删除「${basename(顶层[0])}」?(移入回收站)` : `确定删除选中的 ${顶层.length} 项?(移入回收站)`,
  );
  if (!ok) return;
  let 已删 = 0;
  let 失败 = 0;
  for (const p of 顶层) {
    try {
      if (tabs.isOpen(p) && !(await tabs.close(p))) continue; // 编辑器取消关闭(未保存)→ 跳过该路径而非删除
      await backend.fsDelete(p);
      已删++;
    } catch {
      失败++;
    }
  }
  await reloadTree();
  if (失败 > 0) showToast(`已删除 ${已删} 项,${失败} 项失败`, 'err');
  else showToast(`已删除 ${已删} 项`, 'ok');
}

// ---- 新建工程 ----
function newProjectModal(): Promise<void> {
  return showCustomModal('新建工程', (body, close) => {
    const rName = document.createElement('div');
    rName.className = 'mrow';
    rName.appendChild(document.createElement('label')).textContent = '工程名';
    const inName = document.createElement('input');
    inName.type = 'text';
    inName.value = '我的工程';
    rName.appendChild(inName);

    const rDir = document.createElement('div');
    rDir.className = 'mrow';
    rDir.appendChild(document.createElement('label')).textContent = '父目录';
    const line = document.createElement('div');
    line.className = 'rowline';
    const inDir = document.createElement('input');
    inDir.type = 'text';
    inDir.placeholder = '选择或输入目录';
    const btnDir = document.createElement('button');
    btnDir.className = 'mbtn';
    btnDir.textContent = '选择…';
    btnDir.addEventListener('click', () => {
      void pickDir('选择父目录').then((d) => {
        if (d) inDir.value = d;
      });
    });
    line.append(inDir, btnDir);
    rDir.appendChild(line);

    const rTpl = document.createElement('div');
    rTpl.className = 'mrow';
    rTpl.appendChild(document.createElement('label')).textContent = '模板';
    const sel = document.createElement('select');
    for (const t of PROJECT_TEMPLATES) {
      const opt = document.createElement('option');
      opt.value = t.id;
      opt.textContent = `${t.name} —— ${t.desc}`;
      sel.appendChild(opt);
    }
    rTpl.appendChild(sel);

    const foot = document.createElement('div');
    foot.className = 'm-foot';
    const cancel = document.createElement('button');
    cancel.className = 'mbtn';
    cancel.textContent = '取消';
    const ok = document.createElement('button');
    ok.className = 'mbtn primary';
    ok.textContent = '创建';
    cancel.addEventListener('click', () => close());
    ok.addEventListener('click', () => close({ name: inName.value.trim(), dir: inDir.value.trim(), tpl: sel.value }));
    foot.append(cancel, ok);

    body.append(rName, rDir, rTpl, foot);
    inName.focus();
  }).then(async (result) => {
    const r = result as { name?: string; dir?: string; tpl?: string } | undefined;
    if (!r || !r.name || !r.dir || !r.tpl) return;
    try {
      const created = await createProject(r.dir, r.name, r.tpl);
      showToast(`工程已创建:${created}`, 'ok');
      await openWorkspace(created);
    } catch (err) {
      showToast(`创建工程失败: ${String(err)}`, 'err');
    }
  });
}

// ---- 设置 ----
function settingsModal(): Promise<void> {
  const s = getSettings();
  return showCustomModal(
    '设置',
    (body, close) => {
      const rows: Array<{ key: string; label: string; probe: string; value: string }> = [
        { key: 'lsp', label: `xt_lsp${EXE}(LSP 服务器)`, probe: 'xt_lsp', value: s.lspServerPath },
        { key: 'xtc', label: `xtc${EXE}(编译器)`, probe: 'xtc', value: s.xtcPath },
        { key: 'tiepm', label: `tiepm${EXE}(铁铺包管理器)`, probe: 'tiepm', value: s.tiepmPath },
      ];
      const inputs = new Map<string, HTMLInputElement>();
      for (const row of rows) {
        const r = document.createElement('div');
        r.className = 'mrow';
        r.appendChild(document.createElement('label')).textContent = row.label;
        const line = document.createElement('div');
        line.className = 'rowline';
        const input = document.createElement('input');
        input.type = 'text';
        input.value = row.value;
        input.placeholder = '自动探测';
        inputs.set(row.key, input);
        const btnProbe = document.createElement('button');
        btnProbe.className = 'mbtn';
        btnProbe.textContent = '探测';
        btnProbe.addEventListener('click', () => {
          backend
            .toolLocate(row.probe)
            .then((p) => {
              input.value = p;
              showToast(`在 PATH 找到:${p}`, 'ok');
            })
            .catch((err: unknown) => showToast(`PATH 里没有 ${row.probe}: ${String(err)}`, 'err'));
        });
        const btnPick = document.createElement('button');
        btnPick.className = 'mbtn';
        btnPick.textContent = '选…';
        btnPick.addEventListener('click', () => {
          void pickFile(`选择 ${row.probe}${EXE}`).then((p) => {
            if (p) input.value = p;
          });
        });
        line.append(input, btnProbe, btnPick);
        r.appendChild(line);
        body.appendChild(r);
      }

      // 检查更新：改动即时保存（与侧栏眼睛按钮同风格），跳到设置弹窗自身的保存按钮之外
      const rUpd = document.createElement('div');
      rUpd.className = 'mrow';
      rUpd.appendChild(document.createElement('label')).textContent = '更新';
      const updLine = document.createElement('div');
      updLine.className = 'rowline';
      const cbAuto = document.createElement('input');
      cbAuto.type = 'checkbox';
      cbAuto.checked = getSettings().update?.autoCheck ?? true;
      const lbAuto = document.createElement('label');
      lbAuto.style.cssText = 'display:inline-flex;align-items:center;gap:6px;cursor:pointer';
      lbAuto.append(cbAuto, document.createTextNode('自动检查更新'));
      cbAuto.addEventListener('change', () => {
        void saveSettings({
          ...getSettings(),
          update: { ...(getSettings().update ?? { autoCheck: true }), autoCheck: cbAuto.checked },
        }).catch(() => undefined);
      });
      const btnSkip = document.createElement('button');
      btnSkip.className = 'mbtn';
      const skipped = getSettings().update?.skipVersion;
      btnSkip.textContent = skipped ? `已跳过 v${skipped}（恢复）` : '检查更新';
      btnSkip.addEventListener('click', () => {
        if (getSettings().update?.skipVersion) {
          void resetSkip().then(() => {
            btnSkip.textContent = '检查更新';
          });
        } else {
          void manualCheck();
        }
      });
      updLine.append(lbAuto, btnSkip);
      rUpd.appendChild(updLine);
      body.appendChild(rUpd);

      // 文件树显示由侧栏眼睛按钮控制并持久化,设置弹窗不再重复
      // 外观:编辑器字号/字体、整窗缩放、主题
      const rLook = document.createElement('div');
      rLook.className = 'mrow';
      rLook.appendChild(document.createElement('label')).textContent = '外观';
      const look = document.createElement('div');
      look.className = 'grid2';
      look.style.display = 'grid';
      look.style.gridTemplateColumns = '1fr 1fr';
      look.style.gap = '8px';
      const mkSel = (label: string): { row: HTMLElement; sel: HTMLSelectElement } => {
        const row = document.createElement('div');
        row.className = 'mrow';
        row.appendChild(document.createElement('label')).textContent = label;
        const sel = document.createElement('select');
        row.appendChild(sel);
        return { row, sel };
      };
      const mkIn = (label: string, input: HTMLInputElement): HTMLElement => {
        const row = document.createElement('div');
        row.className = 'mrow';
        row.appendChild(document.createElement('label')).textContent = label;
        row.appendChild(input);
        return row;
      };
      const fSize = document.createElement('input');
      fSize.type = 'number';
      fSize.min = '10';
      fSize.max = '28';
      fSize.value = String(s.editor?.fontSize ?? 14);
      const fFont = document.createElement('button');
      fFont.type = 'button';
      fFont.className = 'mbtn font-picker';
      const fFontText = document.createElement('span');
      fFontText.className = 'font-picker-text';
      const fFontChev = document.createElement('i');
      fFontChev.className = 'codicon codicon-chevron-down';
      fFont.append(fFontText, fFontChev);
      const fontLine = document.createElement('div');
      fontLine.className = 'rowline';
      const fImport = document.createElement('button');
      fImport.type = 'button';
      fImport.className = 'mbtn';
      fImport.textContent = '导入字体…';
      fontLine.append(fFont, fImport);
      const fFontRow = document.createElement('div');
      fFontRow.className = 'mrow';
      fFontRow.appendChild(document.createElement('label')).textContent = '字体';
      fFontRow.appendChild(fontLine);
      fFontRow.style.gridColumn = '1 / -1';
      const fontPreview = document.createElement('div');
      fontPreview.className = 'font-preview';
      const fontPreviewLabel = document.createElement('div');
      fontPreviewLabel.className = 'font-preview-label';
      fontPreviewLabel.textContent = '字体预览';
      const fontPreviewText = document.createElement('div');
      fontPreviewText.className = 'font-preview-text';
      fontPreviewText.textContent = '玄铁 XuanTie 0123456789  <=>  { } [ ]  abcdefg';
      fontPreview.append(fontPreviewLabel, fontPreviewText);
      fFontRow.appendChild(fontPreview);
      let importedFonts = [...(s.importedFonts ?? [])];
      let systemFonts: string[] = [];
      let selectedFont = s.editor?.fontFamily ?? '';
      const applyFontSelection = (value: string): void => {
        selectedFont = value;
        fFontText.textContent = value || '默认（Cascadia Mono）';
        fontPreviewText.style.fontFamily = cssFontFamily(value);
      };
      const fontMenuItems = (): ContextMenuEntry[] => {
        const items: ContextMenuEntry[] = [
          {
            label: '默认（Cascadia Mono）',
            checked: selectedFont === '',
            action: () => applyFontSelection(''),
          },
        ];
        const seen = new Set<string>();
        if (importedFonts.length > 0) {
          items.push({ label: '已导入', header: true });
          for (const f of importedFonts) {
            if (seen.has(f.family)) continue;
            seen.add(f.family);
            items.push({ label: f.family, checked: selectedFont === f.family, action: () => applyFontSelection(f.family) });
          }
        }
        items.push({ label: systemFonts.length > 0 ? '系统字体' : '系统字体（读取中…）', header: true });
        for (const name of systemFonts) {
          if (seen.has(name)) continue;
          seen.add(name);
          items.push({ label: name, checked: selectedFont === name, action: () => applyFontSelection(name) });
        }
        if (selectedFont && !seen.has(selectedFont)) {
          items.push({ label: '自定义/旧设置', checked: true, action: () => applyFontSelection(selectedFont) });
        }
        return items;
      };
      fFont.addEventListener('click', () => {
        const r = fFont.getBoundingClientRect();
        showContextMenu(r.left, r.bottom + 2, fontMenuItems(), 'font-menu');
      });
      applyFontSelection(selectedFont);
      void backend
        .listSystemFonts()
        .then((fonts) => {
          systemFonts = fonts;
        })
        .catch(() => {
          systemFonts = [];
        });
      fImport.addEventListener('click', () => {
        void (async () => {
          let path: string | null = null;
          try {
            const picked = await pickDialog({
              multiple: false,
              title: '导入字体',
              filters: [{ name: '字体文件', extensions: ['ttf', 'otf'] }],
            });
            path = typeof picked === 'string' ? picked : null;
          } catch {
            return;
          }
          if (!path) return;
          try {
            const f = await backend.importFont(path);
            await registerImportedFont(f.family, f.dataUrl);
            importedFonts = importedFonts.filter((x) => x.path !== f.path && x.family !== f.family);
            importedFonts.push({ family: f.family, path: f.path });
            applyFontSelection(f.family);
            showToast(`已导入字体:${f.family}`, 'ok');
          } catch (err) {
            showToast(`导入字体失败: ${String(err)}`, 'err');
          }
        })();
      });
      const zSel = mkSel('整窗缩放');
      for (const z of [80, 90, 100, 110, 125, 150]) {
        const o = document.createElement('option');
        o.value = String(z / 100);
        o.textContent = `${z}%`;
        if ((s.zoom ?? 1) === z / 100) o.selected = true;
        zSel.sel.appendChild(o);
      }
      const tSel = mkSel('主题');
      for (const [v, label] of [['dark', '暗色'], ['light', '亮色']] as const) {
        const o = document.createElement('option');
        o.value = v;
        o.textContent = label;
        if ((s.theme ?? 'dark') === v) o.selected = true;
        tSel.sel.appendChild(o);
      }
      look.append(mkIn('字号', fSize), fFontRow, zSel.row, tSel.row);
      rLook.appendChild(look);
      body.appendChild(rLook);

      // 启动时自动检查铁器更新
      const rAuto = document.createElement('div');
      rAuto.className = 'mrow';
      const check = document.createElement('label');
      check.className = 'checkline';
      const cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.checked = s.autoCheckTiepmUpdates;
      const txt = document.createElement('span');
      txt.textContent = '启动铸造厂时自动检查铁器更新';
      check.append(cb, txt);
      rAuto.appendChild(check);
      body.appendChild(rAuto);

      // 中文输入法自动切换(默认开)
      const rIme = document.createElement('div');
      rIme.className = 'mrow';
      const imeCheck = document.createElement('label');
      imeCheck.className = 'checkline';
      const imeCb = document.createElement('input');
      imeCb.type = 'checkbox';
      imeCb.checked = s.imeAutoSwitch !== false;
      const imeTxt = document.createElement('span');
      imeTxt.textContent = '中文输入法自动切换(字符串内中文 / 代码区英文,字符串内敲冒号切中文)';
      imeCheck.append(imeCb, imeTxt);
      rIme.appendChild(imeCheck);
      body.appendChild(rIme);
      // 玄铁文档(启动自动比对服务端版本,有更新则拉取;此处可手动触发)
      const rDocs = document.createElement('div');
      rDocs.className = 'mrow';
      rDocs.appendChild(document.createElement('label')).textContent =
        `玄铁文档(当前版本:${getSettings().docsVersion ?? '未拉取'})`;
      const lineDocs = document.createElement('div');
      lineDocs.className = 'rowline';
      const btnDocs = document.createElement('button');
      btnDocs.className = 'mbtn';
      btnDocs.textContent = '立即检查更新';
      btnDocs.addEventListener('click', () => {
        btnDocs.disabled = true;
        btnDocs.textContent = '检查中…';
        void checkAndFetchDocs().then((r) => {
          showToast(
            r ? `文档已更新(${r.version},共 ${r.count} 篇)` : '文档已是最新,或服务暂不可达',
            r ? 'ok' : '',
          );
          btnDocs.disabled = false;
          btnDocs.textContent = '立即检查更新';
        });
      });
      lineDocs.appendChild(btnDocs);
      rDocs.appendChild(lineDocs);
      body.appendChild(rDocs);
      // 编译产物目录(「编译」菜单用)
      const rBuild = document.createElement('div');
      rBuild.className = 'mrow';
      rBuild.appendChild(document.createElement('label')).textContent = '编译产物目录(留空 = 工程文件夹\\build)';
      const lineBuild = document.createElement('div');
      lineBuild.className = 'rowline';
      const inBuild = document.createElement('input');
      inBuild.type = 'text';
      inBuild.value = s.buildDir;
      inBuild.placeholder = '留空 = 工程文件夹\\build';
      inputs.set('buildDir', inBuild);
      const btnBuildPick = document.createElement('button');
      btnBuildPick.className = 'mbtn';
      btnBuildPick.textContent = '选…';
      btnBuildPick.addEventListener('click', () => {
        void pickDir('选择编译产物目录').then((d) => {
          if (d) inBuild.value = d;
        });
      });
      lineBuild.append(inBuild, btnBuildPick);
      rBuild.appendChild(lineBuild);
      body.appendChild(rBuild);

      // 开发者分区:AI 链路日志控制台
      const rDev = document.createElement('div');
      rDev.className = 'mrow';
      const devCheck = document.createElement('label');
      devCheck.className = 'checkline';
      const devCb = document.createElement('input');
      devCb.type = 'checkbox';
      devCb.checked = s.devMode ?? false;
      const devTxt = document.createElement('span');
      devTxt.textContent = '开发者模式';
      devCheck.append(devCb, devTxt);
      rDev.appendChild(devCheck);
      const devHint = document.createElement('div');
      devHint.className = 'm-subtitle';
      devHint.style.padding = '2px 0 0';
      devHint.textContent = '开启后智器对话工具栏出现控制台按钮,实时查看 AI 链路日志';
      rDev.appendChild(devHint);
      body.appendChild(rDev);

      const foot = document.createElement('div');
      foot.className = 'm-foot';
      const cancel = document.createElement('button');
      cancel.className = 'mbtn';
      cancel.textContent = '取消';
      const ok = document.createElement('button');
      ok.className = 'mbtn primary';
      ok.textContent = '保存';
      cancel.addEventListener('click', () => close());
      ok.addEventListener('click', () => {
        close({
          lsp: inputs.get('lsp')?.value.trim() ?? '',
          xtc: inputs.get('xtc')?.value.trim() ?? '',
          tiepm: inputs.get('tiepm')?.value.trim() ?? '',
          buildDir: inputs.get('buildDir')?.value.trim() ?? '',
          autoCheckTiepmUpdates: cb.checked,
          imeAutoSwitch: imeCb.checked,
          devMode: devCb.checked,
          editor: { fontSize: Math.max(10, Math.min(28, Number(fSize.value) || 14)), fontFamily: selectedFont.trim() },
          importedFonts,
          zoom: Number(zSel.sel.value) || 1,
          theme: (tSel.sel.value === 'light' ? 'light' : 'dark') as 'dark' | 'light',
        });
      });
      foot.append(cancel, ok);
      body.appendChild(foot);
    },
    '工具链路径留空则按 PATH 自动探测',
    true,
  ).then(async (result) => {
    const r = result as
      | {
          lsp?: string; xtc?: string; tiepm?: string; buildDir?: string;
          autoCheckTiepmUpdates?: boolean;
          imeAutoSwitch?: boolean;
          devMode?: boolean;
          editor?: { fontSize: number; fontFamily: string };
          importedFonts?: { family: string; path: string }[];
          zoom?: number;
          theme?: 'dark' | 'light';
        }
      | undefined;
    if (!r) return;
    try {
      await saveSettings({
        ...getSettings(),
        lspServerPath: r.lsp ?? '',
        xtcPath: r.xtc ?? '',
        tiepmPath: r.tiepm ?? '',
        buildDir: r.buildDir ?? '',
        autoCheckTiepmUpdates: r.autoCheckTiepmUpdates ?? false,
        imeAutoSwitch: r.imeAutoSwitch ?? true,
        devMode: r.devMode ?? false,
        editor: r.editor ?? getSettings().editor,
        importedFonts: r.importedFonts ?? getSettings().importedFonts ?? [],
        zoom: r.zoom ?? getSettings().zoom,
        theme: r.theme ?? getSettings().theme,
      });
      applyEditorPrefs();
      applyTheme();
      void applyZoom();
      applyDevMode();
      showToast('设置已保存', 'ok');
      if (workspace) await startLsp();
    } catch (err) {
      showToast(`保存设置失败: ${String(err)}`, 'err');
    }
  });
}

/** 运行按钮可见性:只有当前 .xt 才显示「运行」;运行中始终显示「停止」。 */
function syncRunButtonVisibility(): void {
  const btn = byId('btn-run');
  const running = term.isRunning();
  const p = tabs.getActivePath();
  const isXt = p !== null && isXtPath(p);
  btn.classList.toggle('hidden', !running && !isXt);
}

/** 顶部「运行」按钮两态:空闲=运行(强调色),运行中=停止(错误色)。由终端会话状态驱动。 */
function setRunButton(running: boolean): void {
  const btn = byId('btn-run');
  btn.classList.toggle('primary', !running);
  btn.classList.toggle('stop', running);
  btn.innerHTML = running
    ? '<i class="codicon codicon-debug-stop"></i>停止'
    : '<i class="codicon codicon-play"></i>运行';
  btn.title = running ? '停止运行会话' : '编译并运行当前文件 (F5)';
  syncRunButtonVisibility();
}

// ---- 运行 / 保存 ----
/** 顶部按钮与 F5 共用:空闲→运行,运行中→停止 */
function toggleRun(): void {
  if (term.isRunning()) {
    if (!term.stopRun()) showToast('没有正在运行的会话');
    return;
  }
  void runActive();
}

/** 解析运行参数文本(空格分隔,双/单引号可包裹带空格参数) */
function parseRunArgs(input: string): string[] {
  const out: string[] = [];
  let cur = '';
  let quote = '';
  let escaped = false;
  for (const ch of input) {
    if (escaped) {
      cur += ch;
      escaped = false;
      continue;
    }
    if (ch === '\\' && quote !== "'") {
      escaped = true;
      continue;
    }
    if (quote) {
      if (ch === quote) quote = '';
      else cur += ch;
      continue;
    }
    if (ch === '"' || ch === "'") {
      quote = ch;
      continue;
    }
    if (ch === ' ' || ch === '\t' || ch === '\n') {
      if (cur) {
        out.push(cur);
        cur = '';
      }
      continue;
    }
    cur += ch;
  }
  if (escaped) cur += '\\';
  if (cur) out.push(cur);
  return out;
}

async function runArgsModal(): Promise<void> {
  const cur = getSettings().runArgs ?? '';
  const next = await promptText('运行参数', '传给程序的命令行参数(可用引号包裹空格)', cur);
  if (next === null) return;
  try {
    await saveSettings({ ...getSettings(), runArgs: next });
    showToast(next.trim() ? '运行参数已保存' : '运行参数已清空', 'ok');
  } catch (err) {
    showToast(`保存运行参数失败: ${String(err)}`, 'err');
  }
}

async function runActive(): Promise<void> {
  const p = tabs.getActivePath();
  if (!p) {
    showToast('没有打开的 .xt 文件', 'err');
    return;
  }
  if (!p.toLowerCase().endsWith('.xt')) {
    showToast('一键运行只支持 .xt 文件', 'err');
    return;
  }
  if (workspace && !p.startsWith(workspace)) {
    showToast('当前文件不在工程目录内', 'err');
    return;
  }
  try {
    await tabs.saveAll();
    setBottomVisible(true);
    // 程序运行结果进「输出」栏,不和普通终端混(用户明确要求)
    setBottomTab('output');
    term.fitOutput();
    await runner.runFile(p, parseRunArgs(getSettings().runArgs ?? ''));
  } catch (err) {
    showToast(String(err), 'err');
  }
}

// ---- 编译(「编译」菜单:产物入 工程build 目录,位置可在设置自定义) ----
async function ensureBuildDir(): Promise<string | null> {
  if (!workspace) {
    showToast('先打开工程文件夹', 'err');
    return null;
  }
  const s = getSettings();
  const dir = s.buildDir && s.buildDir.trim() ? s.buildDir.trim() : backend.joinPath(workspace, 'build');
  try {
    if (!(await backend.fsExists(dir))) await backend.fsCreateDir(dir);
  } catch (err) {
    showToast(`创建编译目录失败: ${String(err)}`, 'err');
    return null;
  }
  return dir;
}

async function compileTo(xtc: string, src: string, out: string): Promise<void> {
  await tabs.saveAll();
  // 编译输出独立「构建」Tab:开始即打提示,消除"清屏后几秒无反应"的黑箱感
  setBottomVisible(true);
  setBottomTab('build');
  buildBadge = 'running';
  renderBuildBadge();
  term.clearBuild();
  term.writeBuild(`\x1b[90m[铸造厂] 编译已开始:${basename(src)}\x1b[0m\r\n`);
  term.writeBuild(`\x1b[90m[铸造厂] 产物:${out}\x1b[0m\r\n`);
  term.writeBuild(`\x1b[90m[铸造厂] 正在处理,详细编译日志如下\x1b[0m\r\n\r\n`);
  await term.runBuild(workspace, xtc, ['tie', src, '-sc', out, '-rz'], (code) => {
    buildBadge = code === 0 ? 'success' : 'failed';
    renderBuildBadge();
    // 编译进程退出即刷新文件树:build 目录里的新产物立即可见
    void reloadTree();
  });
}

async function buildCurrent(): Promise<void> {
  const p = tabs.getActivePath();
  if (!p || !p.toLowerCase().endsWith('.xt')) {
    showToast('没有打开的 .xt 文件', 'err');
    return;
  }
  if (workspace && !p.startsWith(workspace)) {
    showToast('当前文件不在工程目录内', 'err');
    return;
  }
  const dir = await ensureBuildDir();
  if (!dir) return;
  const xtc = await resolveXtc();
  if (!xtc) {
    showToast('未找到 xtc:请在设置里配置,或加入 PATH', 'err');
    return;
  }
  const base = basename(p).replace(/\.xt$/i, '');
  await compileTo(xtc, p, backend.joinPath(dir, `${base}${EXE}`));
}

async function buildProject(): Promise<void> {
  if (!workspace) {
    showToast('先打开工程文件夹', 'err');
    return;
  }
  if (!entryFile) {
    showToast('未在 玄铁.配置.toml 找到 [项目] 入口,无法编译整个项目', 'err');
    return;
  }
  const dir = await ensureBuildDir();
  if (!dir) return;
  const xtc = await resolveXtc();
  if (!xtc) {
    showToast('未找到 xtc:请在设置里配置,或加入 PATH', 'err');
    return;
  }
  const entryPath = backend.joinPath(workspace, entryFile);
  if (!(await backend.fsExists(entryPath))) {
    showToast(`入口文件不存在: ${entryFile}`, 'err');
    return;
  }
  const base = basename(entryFile).replace(/\.xt$/i, '');
  await compileTo(xtc, entryPath, backend.joinPath(dir, `${base}${EXE}`));
}

// ---- 查看(底部面板/侧栏开关) ----
let sidebarVisible = true;

function setSidebarVisible(v: boolean): void {
  sidebarVisible = v;
  L.sidebar.style.display = v ? '' : 'none';
  L.sidebarSplit.style.display = v ? '' : 'none';
}

// ---- 编码 / 管理员模式(状态栏右下角) ----
function updateEncodingDisplay(): void {
  const p = tabs.getActivePath();
  byId('sb-encoding').textContent = p ? (tabs.getEncoding(p) ?? 'UTF-8') : '';
}

async function saveActive(): Promise<void> {
  const p = tabs.getActivePath();
  if (!p) return;
  try {
    await tabs.save(p);
  } catch (err) {
    const msg = String(err);
    if (msg.startsWith('ELEVATE:')) {
      // 权限不足:给出以管理员身份重启的通路(UAC 由用户确认)
      const ok = await confirmBox(
        '权限不足',
        `${basename(msg.slice('ELEVATE:'.length))} 写入被拒绝(需要管理员权限,或文件为只读)。\n以管理员身份重启铸造厂?`,
      );
      if (ok) {
        try {
          await backend.relaunchAsAdmin();
        } catch (relaunchErr) {
          showToast(String(relaunchErr), 'err');
        }
      }
      return;
    }
    showToast(`保存失败: ${msg}`, 'err');
  }
}

function encodingModal(): Promise<void> {
  const p = tabs.getActivePath();
  if (!p) return Promise.resolve();
  const current = tabs.getEncoding(p) ?? 'UTF-8';
  return showCustomModal(
    '文件编码',
    (body, close) => {
      const rCur = document.createElement('div');
      rCur.className = 'mrow';
      rCur.appendChild(document.createElement('label')).textContent = `当前编码:${current} · ${basename(p)}`;
      const rSel = document.createElement('div');
      rSel.className = 'mrow';
      rSel.appendChild(document.createElement('label')).textContent = '目标编码';
      const sel = document.createElement('select');
      for (const enc of ENCODINGS) {
        const opt = document.createElement('option');
        opt.value = enc;
        opt.textContent = enc;
        if (enc === current) opt.selected = true;
        sel.appendChild(opt);
      }
      rSel.appendChild(sel);
      body.append(rCur, rSel);
      const foot = document.createElement('div');
      foot.className = 'm-foot';
      const btnCancel = document.createElement('button');
      btnCancel.className = 'mbtn';
      btnCancel.textContent = '取消';
      const btnReopen = document.createElement('button');
      btnReopen.className = 'mbtn';
      btnReopen.textContent = '以此编码重新打开';
      const btnSave = document.createElement('button');
      btnSave.className = 'mbtn primary';
      btnSave.textContent = '以此编码保存';
      btnCancel.addEventListener('click', () => close());
      btnReopen.addEventListener('click', () => close({ mode: 'reopen', enc: sel.value }));
      btnSave.addEventListener('click', () => close({ mode: 'save', enc: sel.value }));
      foot.append(btnCancel, btnReopen, btnSave);
      body.appendChild(foot);
    },
    '重新打开会丢弃未保存的更改;保存会立即把当前内容写盘',
  ).then(async (result) => {
    const r = result as { mode?: string; enc?: string } | undefined;
    if (!r || !r.enc) return;
    try {
      if (r.mode === 'reopen') {
        await tabs.reopenWith(p, r.enc);
        showToast(`已以 ${r.enc} 重新打开`, 'ok');
      } else if (r.mode === 'save') {
        await tabs.saveWithEncoding(p, r.enc);
        showToast(`已按 ${r.enc} 保存`, 'ok');
      }
      updateEncodingDisplay();
    } catch (err) {
      showToast(String(err), 'err');
    }
  });
}

// ---- 账号(社区账号体系,HTTP 走 Rust 侧) ----
function updateAccountLabel(): void {
  L.accountLabel.textContent = getSettings().account.username || '账号';
}

async function saveAccount(next: Partial<AccountState>): Promise<void> {
  await saveSettings({ ...getSettings(), account: { ...getSettings().account, ...next } });
  updateAccountLabel();
  // 登录/退出后立即重算 AI dock 遮罩(否则登录成功仍停在未登录遮罩)
  updateAiGate();
}

async function aiPlansModal(): Promise<unknown> {
  const acc = getSettings().account;
  const base = acc.baseUrl.replace(/\/+$/, '');
  return showCustomModal(
    '订阅计划',
    (body, close) => {
      const list = document.createElement('div');
      list.style.display = 'flex';
      list.style.flexDirection = 'column';
      list.style.gap = '10px';
      body.appendChild(list);
      const status = document.createElement('div');
      status.className = 'pkg-empty';
      status.textContent = '读取中…';
      list.appendChild(status);
      backend
        .httpJson('GET', base + '/api/ai/plans', null, `xt_session=${acc.cookie}`)
        .then((res) => {
          status.remove();
          const j = JSON.parse(res.body) as {
            ok?: boolean; error?: string;
            data?: { plans?: { id: string; name: string; price: string; credits: number }[] };
          };
          if (!j.ok || !j.data?.plans) throw new Error(j.error ?? `HTTP ${res.status}`);
          for (const p of j.data.plans) {
            const row = document.createElement('div');
            row.className = 'pkg-row';
            const nm = document.createElement('span');
            nm.className = 'pkg-name';
            nm.textContent = p.name;
            const cr = document.createElement('span');
            cr.className = 'pkg-ver';
            const fmtCredits =
              p.credits >= 100000000 ? `${p.credits / 100000000} 亿积分` : `${p.credits / 10000} 万积分`;
            cr.textContent = fmtCredits;
            const buy = document.createElement('button');
            buy.className = 'mbtn';
            buy.textContent = `￥${p.price}/月`;
            buy.addEventListener('click', () => {
              backend
                .httpJson('POST', base + '/api/ai/subscribe', { planId: p.id }, `xt_session=${acc.cookie}`)
                .then((r2) => {
                  const j2 = JSON.parse(r2.body) as { ok?: boolean; error?: string };
                  showToast(j2.error ?? '已提交', j2.ok ? 'ok' : 'err');
                })
                .catch((err: unknown) => showToast(String(err), 'err'));
            });
            row.append(nm, cr, buy);
            list.appendChild(row);
          }
          const note = document.createElement('div');
          note.className = 'pkg-empty';
          note.textContent = '积分 = Token × 后台倍率;订阅额度在每日免费额度耗尽后自动兜底。';
          list.appendChild(note);
        })
        .catch((err: unknown) => {
          status.textContent = String(err);
        });
      const foot = document.createElement('div');
      foot.className = 'm-foot';
      const btnClose = document.createElement('button');
      btnClose.className = 'mbtn primary';
      btnClose.textContent = '关闭';
      btnClose.addEventListener('click', () => close());
      foot.appendChild(btnClose);
      body.appendChild(foot);
    },
    '订阅额度在每日免费额度耗尽后自动兜底',
  );
}

// 云异常说明弹窗(状态栏红字点击)
function showCloudIssueModal(): Promise<unknown> {
  return showCustomModal('未连接玄铁服务器', (body, close) => {
    const box = document.createElement('div');
    box.className = 'mrow';
    box.style.whiteSpace = 'pre-line';
    box.style.lineHeight = '1.8';
    box.textContent =
      '无法连接玄铁官方云服务,可能的原因如下:\n' +
      '1. 当前设备未连接互联网;\n' +
      '2. 玄铁服务器正在维护或临时故障;\n' +
      '3. 本地网络防火墙或代理拦截了连接;\n' +
      '4. 账号服务地址配置有误(可在设置中检查)。';
    body.appendChild(box);
    const foot = document.createElement('div');
    foot.className = 'm-foot';
    const btnRetry = document.createElement('button');
    btnRetry.className = 'mbtn primary';
    btnRetry.textContent = '重新连接';
    btnRetry.addEventListener('click', () => {
      btnRetry.disabled = true;
      btnRetry.textContent = '连接中…';
      void reconnectFlow().finally(() => close());
    });
    const btnOk = document.createElement('button');
    btnOk.className = 'mbtn';
    btnOk.textContent = '确定';
    btnOk.addEventListener('click', () => close());
    foot.append(btnRetry, btnOk);
    body.appendChild(foot);
  });
}

function accountModal(): Promise<void> {
  const acc = getSettings().account;
  const setHead = (title: string): void => {
    const head = document.querySelector('#modal-root .m-head');
    if (head) head.textContent = title;
  };
  if (acc.username && acc.cookie) {
    return showCustomModal(
      '玄铁账户',
      (body, close) => {
        const rName = document.createElement('div');
        rName.className = 'mrow';
        rName.appendChild(document.createElement('label')).textContent = '用户名';
        const name = document.createElement('span');
        name.textContent = acc.username;
        rName.appendChild(name);
        const rSrv = document.createElement('div');
        rSrv.className = 'mrow';
        rSrv.appendChild(document.createElement('label')).textContent = '账号服务';
        const srv = document.createElement('span');
        srv.textContent = acc.baseUrl;
        srv.className = 'linkish';
        srv.addEventListener('click', () => {
          void openUrl(acc.baseUrl);
        });
        rSrv.appendChild(srv);
        body.append(rName, rSrv);

        // AI 用量(登录后拉取)
        const rUsage = document.createElement('div');
        rUsage.className = 'mrow';
        rUsage.appendChild(document.createElement('label')).textContent = 'AI 用量(今日)';
        const usageText = document.createElement('span');
        usageText.textContent = '读取中…';
        usageText.className = 'mono';
        rUsage.appendChild(usageText);
        body.appendChild(rUsage);
        const usageBarWrap = document.createElement('div');
        usageBarWrap.style.height = '6px';
        usageBarWrap.style.borderRadius = '3px';
        usageBarWrap.style.background = 'var(--bg-deep)';
        usageBarWrap.style.overflow = 'hidden';
        const usageBar = document.createElement('div');
        usageBar.style.cssText = 'height:100%;width:0;background:var(--accent);transition:width .3s;';
        usageBarWrap.appendChild(usageBar);
        body.appendChild(usageBarWrap);
        const usageBase = acc.baseUrl.replace(/\/+$/, '');
        backend
          .httpJson('GET', usageBase + '/api/ai/usage', null, `xt_session=${acc.cookie}`)
          .then((res) => {
            const j = JSON.parse(res.body) as {
              ok?: boolean; error?: string;
              data?: { used?: number; dailyLimit?: number; bonus?: number; remaining?: number };
            };
            if (!j.ok || !j.data) throw new Error(j.error ?? `HTTP ${res.status}`);
            const d = j.data;
            const used = d.used ?? 0;
            const total = (d.dailyLimit ?? 0) + (d.bonus ?? 0);
            usageText.textContent = `已用 ${used} / ${total} 积分(今日额度 ${d.dailyLimit ?? 0} + 赠送 ${d.bonus ?? 0},剩余 ${d.remaining ?? 0})`;
            usageBar.style.width = total > 0 ? Math.min(100, (used / total) * 100).toFixed(1) + '%' : '0';
          })
          .catch((err: unknown) => {
            usageText.textContent = `读取失败: ${String(err)}`;
            usageText.style.color = 'var(--err)';
          });

        const foot = document.createElement('div');
        foot.className = 'm-foot';
        const btnPlans = document.createElement('button');
        btnPlans.className = 'mbtn';
        btnPlans.textContent = '订阅计划';
        btnPlans.addEventListener('click', () => {
          close();
          void aiPlansModal();
        });
        const btnOut = document.createElement('button');
        btnOut.className = 'mbtn';
        btnOut.textContent = '退出登录';
        const btnClose = document.createElement('button');
        btnClose.className = 'mbtn primary';
        btnClose.textContent = '关闭';
        btnOut.addEventListener('click', () => close({ mode: 'logout' }));
        btnClose.addEventListener('click', () => close());
        foot.append(btnPlans, btnOut, btnClose);
        body.appendChild(foot);
      },
      '玄铁账户与官方社区、铁铺一号互通',
    ).then(async (result) => {
      if ((result as { mode?: string } | undefined)?.mode !== 'logout') return;
      await accountApi.logout(acc.baseUrl, acc.cookie);
      await saveAccount({ cookie: '', username: '' });
      showToast('已退出登录', 'ok');
    });
  }

  return showCustomModal(
    '登录 玄铁账户',
    (body, close) => {
      // 分段式 Tab(登录/注册),标题随 Tab 切换
      const seg = document.createElement('div');
      seg.className = 'seg';
      const btnLogin = document.createElement('button');
      btnLogin.textContent = '登录';
      const btnReg = document.createElement('button');
      btnReg.textContent = '注册';
      seg.append(btnLogin, btnReg);

      const note = document.createElement('div');
      note.className = 'm-note';

      const form = document.createElement('div');
      form.className = 'mrow';

      const msg = document.createElement('div');
      msg.className = 'm-msg';

      const rSrv = document.createElement('div');
      rSrv.className = 'mrow srv-row';
      rSrv.appendChild(document.createElement('label')).textContent = '社区服务(一般无需修改)';
      const inBase = document.createElement('input');
      inBase.type = 'text';
      inBase.value = acc.baseUrl;
      inBase.placeholder = 'https://bbs.xt.markjy.com';
      rSrv.appendChild(inBase);

      const showLogin = (): void => {
        btnLogin.classList.add('active');
        btnReg.classList.remove('active');
        setHead('登录 玄铁账户');
        note.textContent = '';
        form.innerHTML = '';
        const rA = document.createElement('div');
        rA.className = 'mrow';
        rA.appendChild(document.createElement('label')).textContent = '用户名或邮箱';
        const inA = document.createElement('input');
        inA.type = 'text';
        inA.autocomplete = 'username';
        rA.appendChild(inA);
        const rP = document.createElement('div');
        rP.className = 'mrow';
        rP.appendChild(document.createElement('label')).textContent = '密码';
        const inP = document.createElement('input');
        inP.type = 'password';
        inP.autocomplete = 'current-password';
        inP.addEventListener('keydown', (e) => {
          if (e.key === 'Enter') btnDo.click();
        });
        rP.appendChild(inP);
        const btnDo = document.createElement('button');
        btnDo.className = 'mbtn primary wide';
        btnDo.textContent = '登录';
        btnDo.addEventListener('click', () => {
          msg.textContent = '';
          const base = inBase.value.trim();
          if (!base || !inA.value.trim() || !inP.value) {
            msg.textContent = '请填写账号与密码';
            return;
          }
          btnDo.disabled = true;
          btnDo.textContent = '登录中…';
          accountApi
            .login(base, inA.value.trim(), inP.value)
            .then(({ cookie, username }) => close({ mode: 'login', base, cookie, username }))
            .catch((err: unknown) => {
              msg.textContent = String(err);
              btnDo.disabled = false;
              btnDo.textContent = '登录';
            });
        });
        form.append(rA, rP, btnDo);
        window.setTimeout(() => inA.focus(), 0);
      };

      const showRegister = (): void => {
        btnReg.classList.add('active');
        btnLogin.classList.remove('active');
        setHead('注册 玄铁账户');
        note.textContent = '注册完成后,可直接用这个账号登录官方社区';
        form.innerHTML = '';
        const rE = document.createElement('div');
        rE.className = 'mrow';
        rE.appendChild(document.createElement('label')).textContent = '邮箱';
        const lineE = document.createElement('div');
        lineE.className = 'rowline';
        const inE = document.createElement('input');
        inE.type = 'text';
        const btnCode = document.createElement('button');
        btnCode.className = 'mbtn';
        btnCode.textContent = '发送验证码';
        btnCode.addEventListener('click', () => {
          msg.textContent = '';
          const base = inBase.value.trim();
          if (!base || !inE.value.trim()) {
            msg.textContent = '请先填写邮箱';
            return;
          }
          btnCode.disabled = true;
          btnCode.textContent = '发送中…';
          accountApi
            .sendCode(base, inE.value.trim())
            .then(() => {
              msg.className = 'm-msg ok';
              msg.textContent = '验证码已发送到邮箱';
            })
            .catch((err: unknown) => {
              msg.textContent = String(err);
            })
            .finally(() => {
              btnCode.disabled = false;
              btnCode.textContent = '发送验证码';
            });
        });
        lineE.append(inE, btnCode);
        rE.appendChild(lineE);
        const rC = document.createElement('div');
        rC.className = 'mrow';
        rC.appendChild(document.createElement('label')).textContent = '邮箱验证码';
        const inC = document.createElement('input');
        inC.type = 'text';
        inC.maxLength = 6;
        rC.appendChild(inC);
        const rU = document.createElement('div');
        rU.className = 'mrow';
        rU.appendChild(document.createElement('label')).textContent = '用户名';
        const inU = document.createElement('input');
        inU.type = 'text';
        rU.appendChild(inU);
        const rP = document.createElement('div');
        rP.className = 'mrow';
        rP.appendChild(document.createElement('label')).textContent = '密码';
        const inP = document.createElement('input');
        inP.type = 'password';
        rP.appendChild(inP);
        const rI = document.createElement('div');
        rI.className = 'mrow';
        rI.appendChild(document.createElement('label')).textContent = '邀请码(可选)';
        const inI = document.createElement('input');
        inI.type = 'text';
        rI.appendChild(inI);
        const btnDo = document.createElement('button');
        btnDo.className = 'mbtn primary wide';
        btnDo.textContent = '注册';
        btnDo.addEventListener('click', () => {
          msg.className = 'm-msg';
          msg.textContent = '';
          const base = inBase.value.trim();
          if (!base || !inE.value.trim() || !inC.value.trim() || !inU.value.trim() || !inP.value) {
            msg.textContent = '请填写完整注册信息';
            return;
          }
          btnDo.disabled = true;
          btnDo.textContent = '注册中…';
          accountApi
            .register(base, inE.value.trim(), inC.value.trim(), inU.value.trim(), inP.value, inI.value.trim())
            .then(() => {
              msg.className = 'm-msg ok';
              msg.textContent = '注册成功,请登录';
              showLogin();
              const inA = form.querySelector('input');
              if (inA) inA.value = inU.value.trim();
            })
            .catch((err: unknown) => {
              msg.textContent = String(err);
              btnDo.disabled = false;
              btnDo.textContent = '注册';
            });
        });
        form.append(rE, rC, rU, rP, rI, btnDo);
      };

      btnLogin.addEventListener('click', () => {
        msg.className = 'm-msg';
        msg.textContent = '';
        showLogin();
      });
      btnReg.addEventListener('click', () => {
        msg.className = 'm-msg';
        msg.textContent = '';
        showRegister();
      });
      showLogin();
      body.append(seg, note, form, msg);
      // 社区服务地址是开发者诊断项,非开发者模式下不暴露给普通登录用户
      if (getSettings().devMode) body.appendChild(rSrv);
    },
    '玄铁账户与官方社区、铁铺一号互通',
  ).then(async (result) => {
    const r = result as
      | { mode?: string; base?: string; cookie?: string; username?: string }
      | undefined;
    if (r?.mode === 'login' && r.base && r.cookie && r.username) {
      await saveAccount({ baseUrl: r.base, cookie: r.cookie, username: r.username, loginAt: Date.now() });
      showToast(`已登录:${r.username}`, 'ok');
    }
  });
}

// ---- 铁铺:安装/搜索走独立窗口(tiepm.html);这里只管已装列表与更新标记 ----
// "tiepm-done" 广播给所有窗口:主窗口「更新铁器」队列按包名等它,不等终端退出码。
const tiepmDoneWaiters = new Map<string, (ok: boolean) => void>();
void listen<TiepmDonePayload>('tiepm-done', (e) => {
  const wait = tiepmDoneWaiters.get(e.payload.name);
  if (wait) {
    tiepmDoneWaiters.delete(e.payload.name);
    wait(e.payload.ok);
  }
});

/** 比对本地已装版本与远程索引,返回「可更新:包名 → 最新版」;同时给列表行打橙色标记 */
async function checkTiepmUpdates(tiepmPath: string): Promise<Record<string, string>> {
  const [pkgs, index] = await Promise.all([backend.tiepmPackages(tiepmPath), loadTiepmIndex()]);
  const updates: Record<string, string> = {};
  for (const p of pkgs) {
    if (p.builtin || p.version === '?') continue;
    const latest = index.get(p.name)?.latest;
    if (latest && cmpVer(latest, p.version) > 0) {
      updates[p.name] = latest;
      markPkgUpdate(p.name, latest);
    }
  }
  return updates;
}

function tiepmListModal(): Promise<unknown> {
  return showCustomModal(
    '铁铺 · 已安装铁器',
    (body, close) => {
      const status = document.createElement('div');
      status.className = 'pkg-empty';
      status.textContent = '正在读取…';
      const content = document.createElement('div');
      content.style.display = 'flex';
      content.style.flexDirection = 'column';
      content.style.gap = '10px';

      // 可更新的铁器:包名 → 最新版。检查完填入,行内橙色标记与「更新铁器」按钮都读它。
      let updatable: Record<string, string> = {};
      // 逐个更新期间锁住按钮与刷新,避免重复触发、也避免中途换掉列表
      let busy = false;

      const btnCheck = document.createElement('button');
      btnCheck.className = 'mbtn';
      btnCheck.textContent = '检查更新';
      btnCheck.title = '检查铁铺远程索引中的新版本';
      const btnRefresh = document.createElement('button');
      btnRefresh.className = 'mbtn';
      btnRefresh.textContent = '刷新';
      const btnClose = document.createElement('button');
      btnClose.className = 'mbtn primary';
      btnClose.textContent = '关闭';
      btnClose.addEventListener('click', () => close());

      const setStatus = (text: string): void => {
        status.className = 'pkg-empty';
        status.style.display = '';
        status.textContent = text;
      };

      // 有可更新项 → 按钮变「更新铁器」(橙色主按钮);全部最新 → 退回「检查更新」
      const syncCheckButton = (): void => {
        btnCheck.disabled = busy;
        btnRefresh.disabled = busy;
        if (busy) {
          btnCheck.textContent = '更新中…';
          btnCheck.classList.add('primary');
          btnCheck.title = '正在逐个升级,请稍候';
          return;
        }
        const n = Object.keys(updatable).length;
        if (n > 0) {
          btnCheck.textContent = '更新铁器';
          btnCheck.classList.add('primary');
          btnCheck.title = `把 ${n} 个可更新的铁器逐个升级到最新版`;
          btnClose.classList.remove('primary');
        } else {
          btnCheck.textContent = '检查更新';
          btnCheck.classList.remove('primary');
          btnCheck.title = '检查铁铺远程索引中的新版本';
          btnClose.classList.add('primary');
        }
      };

      const load = (): void => {
        updatable = {};
        syncCheckButton();
        setStatus('正在读取…');
        content.innerHTML = '';
        resolveTiepm()
          .then((tiepmPath) => {
            if (!tiepmPath) {
              setStatus('未找到 tiepm:请在设置里配置,或把它加入 PATH');
              return;
            }
            backend
              .tiepmPackages(tiepmPath)
              .then((pkgs) => {
                status.style.display = 'none';
                const installed = pkgs.filter((p) => !p.builtin);
                const builtin = pkgs.filter((p) => p.builtin);
                // 同名库按版本优先:版本高者生效;版本相同(或版本未知)→ 外置安装版优先。
                // 这里只做列表标注,真正的解析在编译器(同一规则)。
                const inUse = new Map<string, backend.TiepmPkg>();
                const byName = new Map<string, backend.TiepmPkg[]>();
                for (const p of pkgs) byName.set(p.name, [...(byName.get(p.name) ?? []), p]);
                for (const [name, list] of byName) {
                  if (list.length === 1) {
                    inUse.set(name, list[0]);
                    continue;
                  }
                  const inst = list.find((p) => !p.builtin);
                  const built = list.find((p) => p.builtin);
                  if (inst && built) {
                    const v = inst.version === '?' || built.version === '?' ? 0 : cmpVer(inst.version, built.version);
                    inUse.set(name, v >= 0 ? inst : built);
                  }
                }
                const section = (label: string, list: backend.TiepmPkg[], emptyText: string): void => {
                  const head = document.createElement('div');
                  head.className = 'pkg-section';
                  head.textContent = `${label} (${list.length})`;
                  content.appendChild(head);
                  if (list.length === 0) {
                    const empty = document.createElement('div');
                    empty.className = 'pkg-empty';
                    empty.textContent = emptyText;
                    content.appendChild(empty);
                    return;
                  }
                  const listEl = document.createElement('div');
                  listEl.className = 'pkg-list';
                  for (const p of list) {
                    const row = document.createElement('div');
                    row.className = 'pkg-row';
                    const used = inUse.get(p.name) === p;
                    if (used) row.classList.add('pkg-used');
                    if (!p.builtin) row.dataset.pkg = p.name;
                    const nm = document.createElement('span');
                    nm.className = 'pkg-name';
                    nm.textContent = p.name;
                    const ver = document.createElement('span');
                    ver.className = 'pkg-ver';
                    ver.textContent = p.version === '?' ? '版本未知' : `v${p.version}`;
                    row.append(nm);
                  if (used) {
                    const badge = document.createElement('span');
                    badge.className = 'pkg-badge';
                    badge.textContent = '使用中';
                    row.append(badge);
                  }
                  row.append(ver);
                  if (!p.builtin) {
                    const del = document.createElement('button');
                    del.type = 'button';
                    del.className = 'pkg-del';
                    del.textContent = '✕';
                    del.title = '删除该铁器(需二次确认)';
                    del.addEventListener('click', (ev) => {
                      ev.stopPropagation();
                      void (async () => {
                        const ok = await confirmBox(
                          '删除铁器',
                          `确定删除「${p.name}」?将移除目录 ~/.tiepm/已安装/${p.name},不可恢复。`,
                        );
                        if (!ok) return;
                        try {
                          await backend.tiepmRemove(p.name);
                          showToast(`已删除 ${p.name}`, 'ok');
                          load();
                        } catch (err) {
                          showToast(String(err), 'err');
                        }
                      })();
                    });
                    row.append(del);
                  }
                    listEl.appendChild(row);
                  }
                  content.appendChild(listEl);
                };
                section('外置已安装', installed, '未安装任何铁铺包 —— 用「铁铺 → 安装包…」装一个试试');
                section('随玄铁内置', builtin, '未检测到内置库目录');
              })
              .catch((err: unknown) => {
                setStatus(String(err));
              });
          })
          .catch((err: unknown) => {
            setStatus(String(err));
          });
      };

      // 升一个包:tiepm az <名> 就是覆盖安装;成败由 Rust 事件流回报(不再占终端标签)
      const installOne = (name: string): Promise<boolean> =>
        new Promise<boolean>((resolve) => {
          if (tiepmDoneWaiters.has(name)) {
            resolve(false);
            return;
          }
          tiepmDoneWaiters.set(name, resolve);
          tiepmInstallStart(name).catch((err: unknown) => {
            tiepmDoneWaiters.delete(name);
            setStatus(`启动安装失败: ${String(err)}`);
            resolve(false);
          });
        });

      // 成功后把行内版本号就地改成新版并摘掉橙色标记(不必整页重读)
      const markInstalled = (name: string, latest: string): void => {
        const row = content.querySelector(`.pkg-row[data-pkg="${CSS.escape(name)}"]`);
        if (!row) return;
        const ver = row.querySelector('.pkg-ver');
        if (ver) ver.textContent = `v${latest}`;
        row.querySelector('.pkg-upd')?.remove();
      };

      // 逐个更新(全部或单个都走这里):进度写状态行,成败由 Rust 事件流回报
      const updateMany = async (names: string[]): Promise<void> => {
        if (busy || names.length === 0) return;
        busy = true;
        syncCheckButton();
        // 进度输出在铁铺窗口(已开则聚焦);窗口会通过 tiepm-start 自动接管
        void openTiepmWindow().catch(() => undefined);
        let ok = 0;
        const failed: string[] = [];
        for (let i = 0; i < names.length; i++) {
          const name = names[i];
          const latest = updatable[name] ?? '';
          setStatus(
            `正在更新 ${name}${latest ? ` → v${latest}` : ''}(${i + 1}/${names.length}),详细输出在「铁铺」窗口…`,
          );
          const done = await installOne(name);
          if (done) {
            ok++;
            delete updatable[name];
            markInstalled(name, latest);
          } else {
            failed.push(name);
          }
          syncCheckButton();
        }
        busy = false;
        syncCheckButton();
        if (failed.length === 0) {
          setStatus(`更新完成:${ok} 个铁器已升级到最新版`);
        } else {
          setStatus(
            `更新完成:${ok} 个成功,${failed.length} 个失败(${failed.join('、')});可再点「更新铁器」重试`,
          );
        }
      };

      // 行内橙色「可更新」本身就是按钮:点它只升这一个
      content.addEventListener('click', (e) => {
        const chip = (e.target as HTMLElement | null)?.closest('.pkg-upd') as HTMLElement | null;
        if (!chip || busy || chip.dataset.act !== 'update-one') return;
        const name = chip.dataset.name;
        if (name) void updateMany([name]);
      });

      btnCheck.addEventListener('click', () => {
        if (busy) return;
        const names = Object.keys(updatable);
        if (names.length > 0) {
          void updateMany(names);
          return;
        }
        setStatus('正在检查更新(读取远程索引)…');
        void resolveTiepm()
          .then((tiepmPath) => {
            if (!tiepmPath) throw new Error('未找到 tiepm:请在设置里配置,或加入 PATH');
            return checkTiepmUpdates(tiepmPath);
          })
          .then((updates) => {
            updatable = updates;
            syncCheckButton();
            const n = Object.keys(updates).length;
            setStatus(
              n > 0
                ? `检查完成:${n} 个铁器可更新 —— 点「更新铁器」全部升级,或点行内橙色标记单独升级`
                : '检查完成:全部已是最新',
            );
          })
          .catch((err: unknown) => {
            setStatus(`检查失败: ${String(err)}`);
          });
      });
      btnRefresh.addEventListener('click', load);
      const foot = document.createElement('div');
      foot.className = 'm-foot';
      foot.append(btnCheck, btnRefresh, btnClose);
      body.append(status, content, foot);
      load();
    },
    '同名库按版本生效:版本高者优先,版本相同用外置安装版;悬停「✕」可删除外置铁器',
  );
}

async function tiepmCleanAction(): Promise<void> {
  try {
    const tiepm = await resolveTiepm();
    if (!tiepm) {
      showToast('未找到 tiepm:请在设置里配置,或把它加入 PATH', 'err');
      return;
    }
    const msg = await backend.tiepmClean();
    showToast(msg, 'ok');
  } catch (err) {
    showToast(`清理失败: ${String(err)}`, 'err');
  }
}

// 标记某包可更新:在对应行追加橙色「可更新 → v最新版」徽标(徽标可点,只升这一个)
function markPkgUpdate(name: string, latest: string): void {
  const row = document.querySelector(`#modal-root .pkg-row[data-pkg="${CSS.escape(name)}"]`);
  if (!row || row.querySelector('.pkg-upd')) return;
  const chip = document.createElement('span');
  chip.className = 'pkg-upd act';
  chip.textContent = `可更新 → v${latest}`;
  chip.title = `点击把 ${name} 升级到 v${latest}`;
  chip.dataset.act = 'update-one';
  chip.dataset.name = name;
  row.appendChild(chip);
}

// ---- 帮助 / 关于 ----
async function aboutModal(): Promise<void> {
  let ver = '';
  try {
    ver = await getVersion();
  } catch {
    ver = '未知';
  }
  const xtc = await resolveXtc();
  let xtcLine: string;
  if (!xtc) {
    xtcLine = '未找到 xtc(可在设置里指定)';
  } else {
    try {
      xtcLine = await backend.toolVersion(xtc);
    } catch (err) {
      xtcLine = `读取失败: ${String(err)}`;
    }
  }
  await showCustomModal(
    '关于',
    (body, close) => {
      const add = (label: string, value: string | HTMLElement): void => {
        const r = document.createElement('div');
        r.className = 'mrow';
        r.appendChild(document.createElement('label')).textContent = label;
        if (typeof value === 'string') {
          const span = document.createElement('span');
          span.textContent = value;
          r.appendChild(span);
        } else {
          r.appendChild(value);
        }
        body.appendChild(r);
      };
      add('版本', `v${ver || '?'}`);
      add('版权', '© 2026 MARKJY · 玄铁铸造厂');
      const repo = document.createElement('span');
      repo.className = 'linkish';
      repo.textContent = 'github.com/MARKJY-China/XuanTie-Lang';
      repo.addEventListener('click', () => {
        void openUrl('https://github.com/MARKJY-China/XuanTie-Lang');
      });
      add('开源仓库', repo);
      add('官方文档', 'xt.markjy.com');
      add('当前编译器', xtcLine);
      const foot = document.createElement('div');
      foot.className = 'm-foot';
      const chk = document.createElement('button');
      chk.className = 'mbtn';
      chk.textContent = '检查更新';
      chk.addEventListener('click', () => {
        void manualCheck();
      });
      foot.appendChild(chk);
      const ok = document.createElement('button');
      ok.className = 'mbtn primary';
      ok.textContent = '确定';
      ok.addEventListener('click', () => close());
      foot.appendChild(ok);
      body.appendChild(foot);
    },
    '玄铁语言官方 IDE(Tauri 2 + Monaco 过渡壳)',
  );
}

// ---- 工具栏 / 菜单栏 / 快捷键 ----
function bindUi(): void {
  // WebView2 原生右键菜单是英文:除编辑器(Monaco 自带中文菜单)与输入框外一律禁用。
  // Monaco 在自己的节点上已 preventDefault,这里只兜其余区域。
  document.addEventListener('contextmenu', (e) => {
    if (e.defaultPrevented) return;
    const t = e.target as HTMLElement | null;
    if (t?.closest('input, textarea')) return;
    e.preventDefault();
  });

  // 编辑器选中浮层(Trae 式):选中代码浮出「编辑 / 添加到对话」(Ctrl+I / Ctrl+U)
  const selTools = new SelectionTools(editor, L.editorHost, {
    onEdit: (ref, instruction) => {
      setAiDock(true);
      aiPanel.sendSelectionEdit(ref, instruction);
    },
    onAddToChat: (ref) => {
      setAiDock(true);
      aiPanel.addRef({ kind: 'code', ...ref });
    },
  });
  editor.addCommand(monaco.KeyMod.CtrlCmd | monaco.KeyCode.KeyI, () => selTools.triggerEdit());
  editor.addCommand(monaco.KeyMod.CtrlCmd | monaco.KeyCode.KeyU, () => selTools.triggerAdd());

  // 文本区「添加到对话」:松开鼠标即捕获选中文本(终端/构建共用);xterm 选区不随点击丢失
  const attachSelectionAdder = (
    host: HTMLElement,
    getText: () => string,
    makeRef: (text: string) => { kind: 'terminal' | 'build'; path: string; text: string },
  ): void => {
    let pop: HTMLElement | null = null;
    const hide = (): void => {
      pop?.remove();
      pop = null;
    };
    host.addEventListener('mouseup', (e) => {
      if (e.button !== 0) return;
      window.setTimeout(() => {
        const text = getText().trim();
        hide();
        if (!text) return;
        const btn = document.createElement('button');
        btn.className = 'sel-add-pop';
        btn.innerHTML = '<i class="codicon codicon-add"></i>添加到对话';
        btn.style.left = `${Math.max(8, Math.min(e.clientX, window.innerWidth - 150))}px`;
        btn.style.top = `${Math.max(8, e.clientY - 36)}px`;
        btn.addEventListener('mousedown', (ev) => {
          ev.preventDefault();
          ev.stopPropagation();
        });
        btn.addEventListener('click', () => {
          setAiDock(true);
          aiPanel.addRef(makeRef(text));
          hide();
        });
        pop = btn;
        document.body.appendChild(btn);
      }, 0);
    });
    document.addEventListener(
      'mousedown',
      (e) => {
        if (pop && !pop.contains(e.target as Node)) hide();
      },
      true,
    );
    host.addEventListener('scroll', hide, true);
  };
  attachSelectionAdder(L.termHost, () => term.activeSelection(), (t) => ({ kind: 'terminal', path: '终端输出', text: t }));
  attachSelectionAdder(L.buildHost, () => term.buildSelection(), (t) => ({ kind: 'build', path: '构建输出', text: t }));

  const openFolder = (): void => {
    void pickDir('选择玄铁工程文件夹').then((d) => {
      if (d) void openWorkspace(d);
    });
  };

  /** 打开最近工程:目录已不存在时提示并从最近列表移除(VSCode 行为) */
  const openRecentWorkspace = async (dir: string): Promise<void> => {
    if (!(await backend.fsExists(dir))) {
      showToast('该工程文件夹已不存在,已从最近列表移除', 'err');
      await saveSettings({
        ...getSettings(),
        recentWorkspaces: (getSettings().recentWorkspaces ?? []).filter((p) => p !== dir),
      }).catch(() => undefined);
      return;
    }
    await openWorkspace(dir);
  };

  // VSCode 式菜单栏:只放铸造厂支持的功能
  initMenus(
    [
      {
        btn: L.menubarFileBtn,
        items: [
          { act: 'new-window', label: '打开新窗口' },
          { act: 'open-folder', label: '打开文件夹…' },
          { act: 'new-project', label: '新建工程…' },
          {
            act: 'open-recent',
            label: '打开最近工程',
            // 动态子菜单:每次打开菜单时求值,取最新最近列表(VSCode 式,含清除入口)
            submenu: () => {
              const recents = getSettings().recentWorkspaces ?? [];
              if (recents.length === 0) return [{ act: 'noop', label: '(暂无最近工程)' }];
              return [
                ...recents.map((p, i) => ({ act: `recent-open:${i}`, label: p })),
                { act: 'sep', label: '' },
                { act: 'recent-clear', label: '清除最近打开记录' },
              ];
            },
          },
          { act: 'sep', label: '' },
          { act: 'save', label: '保存', shortcut: 'Ctrl+S' },
          { act: 'save-all', label: '全部保存' },
          { act: 'sep', label: '' },
          { act: 'refresh-tree', label: '刷新文件树' },
          { act: 'sep', label: '' },
          { act: 'relaunch-admin', label: '以管理员身份重启' },
        ],
      },
      {
        btn: L.menubarEditBtn,
        items: [
          { act: 'undo', label: '撤销', shortcut: 'Ctrl+Z' },
          { act: 'redo', label: '重做', shortcut: 'Ctrl+Y' },
          { act: 'sep', label: '' },
          { act: 'find', label: '查找', shortcut: 'Ctrl+F' },
          { act: 'replace', label: '替换', shortcut: 'Ctrl+H' },
          { act: 'sep', label: '' },
          { act: 'comment', label: '切换行注释', shortcut: 'Ctrl+/' },
        ],
      },
      {
        btn: L.menubarViewBtn,
        items: [
          { act: 'view-bottom', label: '切换终端面板', shortcut: 'Ctrl+`' },
          { act: 'view-sidebar', label: '切换文件树侧栏' },
          { act: 'view-ai', label: '切换智器对话' },
        ],
      },
      {
        btn: L.menubarBuildBtn,
        items: [
          { act: 'build-file', label: '编译当前文件', shortcut: 'Ctrl+Shift+B' },
          { act: 'build-project', label: '编译整个项目' },
          { act: 'run-args', label: '设置运行参数…' },
        ],
      },
      {
        btn: L.menubarTermBtn,
        items: [
          { act: 'term-new', label: '新建终端', shortcut: 'Ctrl+Shift+`' },
          { act: 'term-clear', label: '清空当前终端' },
          { act: 'term-close', label: '关闭当前会话' },
        ],
      },
      {
        btn: L.menubarHelpBtn,
        items: [
          { act: 'help-api-docs', label: 'API 文档书' },
          { act: 'help-docs', label: '官方文档 (xt.markjy.com)' },
          { act: 'sep', label: '' },
          { act: 'feedback', label: '反馈问题' },
          { act: 'sep', label: '' },
          { act: 'help-about', label: '关于铸造厂…' },
        ],
      },
    ],
    handleMenuAct,
  );

  // macOS 系统菜单桥接:系统菜单点击走同一动作链(菜单项 id 即 act);
  // 自绘菜单行隐藏,由屏幕顶部系统菜单接管(Windows/Linux 保留自绘菜单行)
  function handleMenuAct(act: string): void {
      if (act === 'new-window') {
        void backend.openIdeWindow().catch((err: unknown) => showToast(`打开新窗口失败: ${String(err)}`, 'err'));
      } else if (act === 'open-folder') openFolder();
      else if (act === 'new-project') void newProjectModal();
      else if (act.startsWith('recent-open:')) {
        const idx = Number(act.slice('recent-open:'.length));
        const dir = (getSettings().recentWorkspaces ?? [])[idx];
        if (dir) void openRecentWorkspace(dir);
      } else if (act === 'recent-clear') {
        void saveSettings({ ...getSettings(), recentWorkspaces: [] })
          .then(() => showToast('已清除最近打开记录', 'ok'))
          .catch((err: unknown) => showToast(String(err), 'err'));
      } else if (act === 'feedback') {
        aiPanel.openFeedback();
      } else if (act === 'relaunch-admin') {
        void (async () => {
          if (await backend.isElevated()) {
            showToast('当前已是管理员模式', 'ok');
            return;
          }
          await backend.relaunchAsAdmin();
        })().catch((err: unknown) => showToast(String(err), 'err'));
      }
      else if (act === 'save') void saveActive();
      else if (act === 'save-all') void tabs.saveAll().catch((err: unknown) => showToast(`保存失败: ${String(err)}`, 'err'));
      else if (act === 'refresh-tree') void reloadTree();
      else if (act === 'undo') editor.trigger('menubar', 'undo', null);
      else if (act === 'redo') editor.trigger('menubar', 'redo', null);
      else if (act === 'find') {
        editor.focus();
        editor.trigger('menubar', 'actions.find', null);
      } else if (act === 'replace') {
        editor.focus();
        editor.trigger('menubar', 'editor.action.startFindReplaceAction', null);
      } else if (act === 'comment') editor.trigger('menubar', 'editor.action.commentLine', null);
      else if (act === 'view-bottom') {
        setBottomVisible(L.bottomPanel.classList.contains('hidden'));
      } else if (act === 'view-sidebar') {
        setSidebarVisible(!sidebarVisible);
      } else if (act === 'view-ai') {
        setAiDock(!aiDockOpen);
      } else if (act === 'build-file') {
        void buildCurrent();
      } else if (act === 'build-project') {
        void buildProject();
      } else if (act === 'run-args') {
        void runArgsModal();
      } else if (act === 'term-new') {
        if (!workspace) {
          showToast('先打开工程文件夹再新建终端', 'err');
          return;
        }
        setBottomVisible(true);
        setBottomTab('term');
        void term.newSession(workspace);
      } else if (act === 'term-clear') {
        term.clearActive();
      } else if (act === 'term-close') {
        void term.closeActive();
      } else if (act === 'help-api-docs') {
        void openDocsWindow().catch((err: unknown) => showToast(`打开 API 文档书失败: ${String(err)}`, 'err'));
      } else if (act === 'help-docs') {
        void openUrl('https://xt.markjy.com');
      } else if (act === 'help-about') {
        void aboutModal();
      }
  }

  // macOS:监听系统菜单点击 → 走 handleMenuAct;隐藏自绘菜单行(系统菜单接管)
  if (navigator.userAgent.includes('Macintosh')) {
    document.querySelector<HTMLElement>('.menubar')?.style.setProperty('display', 'none');
    void listen<string>('menu-act', (e) => handleMenuAct(e.payload)).catch(() => undefined);
  }

  byId('wl-open').addEventListener('click', openFolder);
  byId('wl-new').addEventListener('click', () => void newProjectModal());
  byId('btn-run').addEventListener('click', () => toggleRun());
  L.btnRefreshTree.addEventListener('click', () => void reloadTree());
  L.btnEye.addEventListener('click', () => {
    const cur = getSettings().treeDisplay ?? defaultSettings().treeDisplay;
    const next = EYE_ORDER[(EYE_ORDER.indexOf(cur) + 1) % EYE_ORDER.length];
    fileTree.setDisplay(next);
    void saveSettings({ ...getSettings(), treeDisplay: next })
      .then(applyEye)
      .catch(() => applyEye());
  });
  byId('btn-settings').addEventListener('click', () => void settingsModal());
  L.btabTerm.addEventListener('click', () => setBottomTab('term'));
  L.btabOutput.addEventListener('click', () => {
    setBottomTab('output');
    term.fitOutput();
  });
  byId('sb-cloud').addEventListener('click', () => {
    void showCloudIssueModal();
  });
  L.btabBuild.addEventListener('click', () => {
    setBottomTab('build');
    term.fitBuild();
    // 成功绿点被用户看过即隐藏;失败红叹号保留至下次编译
    if (buildBadge === 'success') {
      buildBadge = 'idle';
      renderBuildBadge();
    }
  });
  L.btabProblems.addEventListener('click', () => setBottomTab('problems'));
  byId('sb-encoding').addEventListener('click', () => void encodingModal());
  L.btnAccount.addEventListener('click', () => void accountModal());
  // 账号状态变化后面板无需重建:getAccount 每次发送时实时读取设置

  // 铁铺下拉:用事件委托而不是逐个 .dd-item 绑定。
  // 逐个绑定的写法有个隐患:bindUi 前面任何一行抛错,这里就整段没绑上,表现为"点菜单没反应"。
  const tiepmMenu = byId('menu-tiepm');
  tiepmMenu.addEventListener('click', (e) => {
    const el = (e.target as HTMLElement | null)?.closest('.dd-item') as HTMLElement | null;
    if (!el || !tiepmMenu.contains(el)) return;
    const act = el.dataset.act ?? '';
    if (act === 'install' || act === 'search') {
      // 安装/搜索统一进独立铁铺窗口:同一个输入框,搜索看结果,安装直接把输入当包名
      void openTiepmWindow().catch((err: unknown) =>
        showToast(`打开铁铺窗口失败: ${String(err)}`, 'err'),
      );
    } else if (act === 'list') {
      void tiepmListModal();
    } else if (act === 'clean') {
      void tiepmCleanAction();
    }
  });

  window.addEventListener('keydown', (e) => {
    // .xtui 设计器模式下 Monaco 不可见,撤销/重做转发到编辑器(设计器每次落点都是一步可撤销编辑)
    if (
      isXtuiActive() &&
      (e.ctrlKey || e.metaKey) &&
      !e.altKey &&
      (e.code === 'KeyZ' || e.code === 'KeyY') &&
      !(e.target instanceof HTMLInputElement) &&
      !(e.target instanceof HTMLTextAreaElement)
    ) {
      e.preventDefault();
      const redo = e.code === 'KeyY' || e.shiftKey;
      editor.trigger('xtui-designer', redo ? 'redo' : 'undo', null);
      return;
    }
    if (e.ctrlKey && !e.shiftKey && !e.altKey && e.code === 'KeyS') {
      e.preventDefault();
      void saveActive();
    } else if (e.ctrlKey && e.shiftKey && !e.altKey && e.code === 'KeyB') {
      e.preventDefault();
      void buildCurrent();
    } else if (e.ctrlKey && e.shiftKey && e.code === 'Backquote') {
      e.preventDefault();
      if (!workspace) {
        showToast('先打开工程文件夹再新建终端', 'err');
        return;
      }
      setBottomVisible(true);
      setBottomTab('term');
      void term.newSession(workspace);
    } else if (e.ctrlKey && !e.shiftKey && e.code === 'Backquote') {
      e.preventDefault();
      setBottomVisible(L.bottomPanel.classList.contains('hidden'));
    } else if (e.code === 'F5') {
      e.preventDefault();
      toggleRun();
    }
  });

  window.addEventListener('beforeunload', () => {
    term.disposeAll();
    void lsp.stop();
  });
}

function applyTheme(): void {
  const light = getSettings().theme === 'light';
  document.body.classList.toggle('light', light);
  monaco.editor.setTheme(light ? 'xuantie-light' : 'xuantie-dark');
  term.setTheme(light);
}

// 开发者模式:控制台按钮显隐 + 日志采集开关(TS 总线与 Rust 中枢同步)
function applyDevMode(): void {
  const on = getSettings().devMode === true;
  L.aiConsoleBtn.style.display = on ? '' : 'none';
  setAiLogEnabled(on, (v) => void backend.aiLogSetEnabled(v).catch(() => undefined));
}

const DEFAULT_FONT_CSS = '"Cascadia Mono", Consolas, "Microsoft YaHei UI", monospace';
const loadedFontFaces = new Set<string>();

/** 设置里存的是单个字体族名;兼容旧版直接存 CSS 字体列表的写法。 */
function cssFontFamily(raw: string | undefined): string {
  const v = (raw ?? '').trim();
  if (!v) return DEFAULT_FONT_CSS;
  if (v.includes(',') || v.includes('"') || v.includes("'")) return v;
  return `"${v.replace(/\\/g, '\\\\').replace(/"/g, '\\"')}", ${DEFAULT_FONT_CSS}`;
}

async function registerImportedFont(family: string, dataUrl: string): Promise<void> {
  const face = new FontFace(family, `url("${dataUrl}")`);
  await face.load();
  document.fonts.add(face);
  loadedFontFaces.add(family);
}

/** 启动时登记设置里保存的已导入字体;失败只影响该字体,不阻塞 IDE。 */
async function loadImportedFonts(): Promise<void> {
  for (const f of getSettings().importedFonts ?? []) {
    if (!f.family || !f.path || loadedFontFaces.has(f.family)) continue;
    try {
      await registerImportedFont(f.family, await backend.fontDataUrl(f.path));
    } catch {
      // 文件被删除/损坏:回退系统字体
    }
  }
}

function applyEditorPrefs(): void {
  const e = getSettings().editor;
  editor.updateOptions({
    fontSize: e.fontSize ?? 14,
    fontFamily: cssFontFamily(e.fontFamily),
  });
  monaco.editor.remeasureFonts();
}

async function applyZoom(): Promise<void> {
  const z = getSettings().zoom ?? 1;
  try {
    await getCurrentWebview().setZoom(z);
  } catch {
    // 缩放失败不阻塞
  }
}

async function boot(): Promise<void> {
  await loadSettings();
  restoreAiDockWidth();
  // aiPanel 构造早于 loadSettings:设置驱动的按钮标签在 boot 里统一补一次刷新
  // (modeBtn 审批模式 / thinkBtn 思考档位 / modelBtn 模型标签,取数链与菜单同源)
  aiPanel.refreshModeLabel();
  aiPanel.refreshThinkLabel();
  aiPanel.refreshModelLabel();
  fileTree.setDisplay(getSettings().treeDisplay ?? defaultSettings().treeDisplay);
  applyEye();
  // 恢复上一次的界面布局(AI dock 开关 + 窗口尺寸 + 缩放 + 主题)
  // 仅冷启动恢复窗口尺寸:dev 模式(vite)下保存文件会触发整页热重载,若每次都
  // 重新 setSize 会把窗口强制跳回记忆尺寸(用户刚手动调过的窗口被拉回旧值),
  // 叠加无边框窗口在 macOS 上 resize 时渲染区不同步 → 窗口反复乱闪/内容错位。
  // sessionStorage 在同一窗口的热重载后保留,冷启动为空 → 只在冷启动执行一次。
  // onResized 的 payload 是帧缓冲像素,旧版误当逻辑尺寸存过(Retina 2x 下放大 2 倍,
  // 窗口 5120×3328 超出屏幕只露左上角 → 其余空白);故启动时用主显示器逻辑尺寸
  // 校验记忆值,超屏(脏物理数据)则忽略,回落到配置默认窗口尺寸。
  const uiPrev = getSettings().ui;
  if (sessionStorage.getItem('xt-ui-ready') === null) {
    sessionStorage.setItem('xt-ui-ready', '1');
    const w0 = getCurrentWindow();
    const mon = await currentMonitor().catch(() => null);
    const scale = mon ? mon.scaleFactor : await w0.scaleFactor().catch(() => 1);
    const lw = mon ? mon.size.width / scale : 0;
    const lh = mon ? mon.size.height / scale : 0;
    if (uiPrev?.w && uiPrev?.h && lw > 0 && lh > 0 && uiPrev.w <= lw - 40 && uiPrev.h <= lh - 40) {
      // 记忆值为逻辑尺寸(记录侧已按 scaleFactor 归一),用 LogicalSize 应用
      void w0.setSize(new LogicalSize(uiPrev.w, uiPrev.h)).catch(() => undefined);
    }
  }
  if (getSettings().zoom) void applyZoom();
  await loadImportedFonts();
  applyTheme();
  applyEditorPrefs();
  applyDevMode();
  installGlobalErrorHooks();
  if (getSettings().ui?.aiDock) setAiDock(true);
  L.aiConsoleBtn.addEventListener('click', () => {
    void backend.openAiConsole().catch((err: unknown) => showToast(`打开控制台失败: ${String(err)}`, 'err'));
  });
  // 窗口尺寸记忆(防抖;最大化时不记)
  // onResized 的 payload 是帧缓冲像素(Retina 下 = 逻辑×2);记录时按 scaleFactor
  // 归一为逻辑尺寸,启动恢复时才不会把窗口放大 2 倍超出屏幕。
  let sizeTimer: number | undefined;
  getCurrentWindow().onResized((e) => {
    window.clearTimeout(sizeTimer);
    sizeTimer = window.setTimeout(() => {
      // macOS 手动"铺满可用工作区"态等价于最大化,同样不记(否则重启后窗口变满屏)
      const maxedP = navigator.userAgent.includes('Macintosh')
        ? invoke<boolean>('mac_maximized')
        : getCurrentWindow().isMaximized();
      void maxedP.then((maxed) => {
        if (maxed) return;
        const { width, height } = e.payload as unknown as { width: number; height: number };
        void getCurrentWindow()
          .scaleFactor()
          .then((sf) => {
            const w = Math.round(width / sf);
            const h = Math.round(height / sf);
            void saveSettings({
              ...getSettings(),
              ui: { ...getSettings().ui, w, h },
            }).catch(() => undefined);
          })
          .catch(() => undefined);
      });
    }, 800);
  });
  // 管理员模式标识(普通模式不显示文字)
  backend
    .isElevated()
    .then((elevated) => {
      if (elevated) byId('sb-mode').style.display = '';
    })
    .catch(() => undefined);
  // 账号:7 天强制过期;未过期则静默校验会话,失效即清理
  const acc = getSettings().account;
  const LOGIN_TTL = 7 * 24 * 60 * 60 * 1000;
  if (acc.cookie && acc.baseUrl) {
    if (acc.loginAt && Date.now() - acc.loginAt > LOGIN_TTL) {
      void saveAccount({ cookie: '', username: '', loginAt: 0 });
      showToast('登录已过期(7 天),请重新登录', 'err');
    } else {
      accountApi.verify(acc.baseUrl, acc.cookie).then((name) => {
        if (name) {
          if (name !== acc.username) void saveAccount({ username: name });
        } else {
          void saveAccount({ cookie: '', username: '', loginAt: 0 });
        }
      });
    }
  }
  // 启动自动检查铁器更新(设置开启时)
  if (getSettings().autoCheckTiepmUpdates) {
    void (async () => {
      const tiepm = await resolveTiepm();
      if (!tiepm) return;
      const n = await checkTiepmUpdates(tiepm)
        .then((updates) => Object.keys(updates).length)
        .catch(() => -1);
      if (n > 0) showToast(`铁铺更新:${n} 个铁器有新版本,列表页可查看`, 'ok');
    })();
  }
  // 检查更新（官方 updater 插件）：默认开机约 5 秒静默检查一次，之后每 6 小时；
  // 有未保存文件时，安装前先确认（安装会关闭 IDE）
  initUpdater({
    el: byId('sb-update'),
    beforeInstall: async () => {
      const dirty = tabs.dirtyPaths();
      if (dirty.length === 0) return true;
      return confirmBox('安装新版本', `还有 ${dirty.length} 个文件未保存，安装会关闭 IDE。继续安装？`);
    },
  });
  // 启动自动检查玄铁文档(服务端版本号比对;有更新则拉取到本地供 AI 按需阅读)
  void checkAndFetchDocs().then((r) => {
    if (r) showToast(`玄铁文档已更新(版本 ${r.version},共 ${r.count} 篇)`, 'ok');
  });
  // 启动拉取后台自定义的玄铁基础认知块(有网即覆盖本地缓存;离线沿用本地/内置)
  void refreshAiPrimer();
  updateAccountLabel();
  const s = getSettings();
  void getVersion()
    .then((ver) => {
      const el = document.getElementById('wl-ver');
      if (el) el.textContent = `v${ver}`;
    })
    .catch(() => undefined);
  if (!newWindowMode && s.lastWorkspace) {
    L.welcomeRec.textContent = `最近打开:${s.lastWorkspace}`;
    L.welcomeRec.addEventListener('click', () => void openWorkspace(s.lastWorkspace));
    if (await backend.fsExists(s.lastWorkspace)) {
      await openWorkspace(s.lastWorkspace);
    }
  }
}

// bindUi 任何一行抛错都会让"后面的绑定"静默失效(表现为按钮/菜单点了没反应),
// 所以显式兜住并留痕,而不是让异常死在 Promise 之外。
try {
  bindUi();
} catch (err) {
  console.error('[铸造厂] 界面绑定失败(部分按钮/菜单将无反应):', err);
  showToast(`界面初始化失败: ${String(err)}`, 'err');
}
void boot();
