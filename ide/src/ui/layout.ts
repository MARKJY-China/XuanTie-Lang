// DOM 骨架、面板尺寸分割条、VSCode 式菜单栏、自绘标题栏(纯 DOM,无框架)
// 图标纪律(AGENTS.md):禁止 Emoji,一律 @vscode/codicons + 玄铁图标
// 窗口左上角图标:IDE 专属橙色图标(与 Dock/系统图标同源,不用玄铁语言标)
import xtIco from '../assets/xt-ide.ico';

export interface LayoutHandles {
  app: HTMLElement;
  toolbar: HTMLElement;
  sidebar: HTMLElement;
  sidebarTitle: HTMLElement;
  btnEye: HTMLElement;
  eyeIco: HTMLElement;
  btnRefreshTree: HTMLElement;
  treeHost: HTMLElement;
  sidebarSplit: HTMLElement;
  tabbar: HTMLElement;
  btnMdToggle: HTMLButtonElement;
  markdownHost: HTMLElement;
  designerHost: HTMLElement;
  monacoHost: HTMLElement;
  welcome: HTMLElement;
  welcomeRec: HTMLElement;
  bottomPanel: HTMLElement;
  bottomSplit: HTMLElement;
  btabTerm: HTMLElement;
  btabOutput: HTMLElement;
  btabBuild: HTMLElement;
  btabProblems: HTMLElement;
  badgeBuild: HTMLElement;
  badgeProblems: HTMLElement;
  termSessionBar: HTMLElement;
  termHost: HTMLElement;
  outputHost: HTMLElement;
  buildHost: HTMLElement;
  problemsHost: HTMLElement;
  aiDock: HTMLElement;
  aiSplit: HTMLElement;
  aiMsgs: HTMLElement;
  aiRefChips: HTMLElement;
  aiAttachBar: HTMLElement;
  btnAiAttach: HTMLElement;
  aiStatsBar: HTMLElement;
  aiStatTurn: HTMLElement;
  aiStatUsage: HTMLElement;
  aiStatCtx: HTMLElement;
  editorHost: HTMLElement;
  aiInput: HTMLTextAreaElement;
  btnAiNew: HTMLElement;
  btnAiHistory: HTMLElement;
  btnAiOutline: HTMLElement;
  btnAiSettings: HTMLElement;
  btnAiClose: HTMLElement;
  btnAiSend: HTMLElement;
  aiModelBtn: HTMLElement;
  aiAgentBtn: HTMLElement;
  aiModeBtn: HTMLElement;
  aiApprovals: HTMLElement;
  aiDrag: HTMLElement;
  aiOutline: HTMLElement;
  aiScrollBottom: HTMLElement;
  aiConsoleBtn: HTMLElement;
  aiMask: HTMLElement;
  aiMaskText: HTMLElement;
  aiMaskBtn: HTMLElement;
  aiBody: HTMLElement;
  statusbar: HTMLElement;
  menubarFileBtn: HTMLElement;
  menubarEditBtn: HTMLElement;
  menubarViewBtn: HTMLElement;
  menubarBuildBtn: HTMLElement;
  menubarTermBtn: HTMLElement;
  menubarHelpBtn: HTMLElement;
  winMin: HTMLElement;
  winMax: HTMLElement;
  winMaxIco: HTMLElement;
  winClose: HTMLElement;
  btnAccount: HTMLElement;
  accountLabel: HTMLElement;
}

const TEMPLATE = `
<div id="toolbar">
  <img class="titlebar-ico" src="${xtIco}" alt="" draggable="false" />
  <div class="menubar">
    <button class="menu-btn" id="menu-btn-file">文件(F)</button>
    <button class="menu-btn" id="menu-btn-edit">编辑(E)</button>
    <button class="menu-btn" id="menu-btn-view">查看(V)</button>
    <button class="menu-btn" id="menu-btn-build">编译(B)</button>
    <button class="menu-btn" id="menu-btn-term">终端(T)</button>
    <button class="menu-btn" id="menu-btn-help">帮助(H)</button>
  </div>
  <div class="spacer"></div>
  <button class="tbtn primary" id="btn-run" title="编译并运行当前文件 (F5)"><i class="codicon codicon-play"></i>运行</button>
  <div class="menu-anchor" id="tiepm-anchor">
    <button class="tbtn" id="btn-tiepm"><i class="codicon codicon-package"></i>铁铺<i class="codicon codicon-chevron-down caret"></i></button>
    <div class="dropdown" id="menu-tiepm">
      <div class="dd-item" data-act="install">安装包…</div>
      <div class="dd-item" data-act="search">搜索包…</div>
      <div class="dd-item" data-act="list">列出已装</div>
      <div class="dd-item" data-act="clean">清理缓存</div>
    </div>
  </div>
  <button class="tbtn" id="btn-settings" title="工具链路径设置"><i class="codicon codicon-settings-gear"></i>设置</button>
  <button class="tbtn" id="btn-account" title="玄铁社区账号"><i class="codicon codicon-account"></i><span id="account-label">账号</span></button>
  <div class="sep"></div>
  <div id="win-controls">
    <button class="winbtn" id="win-min" title="最小化"><i class="codicon codicon-chrome-minimize"></i></button>
    <button class="winbtn" id="win-max" title="最大化"><i class="codicon codicon-chrome-maximize" id="win-max-ico"></i></button>
    <button class="winbtn winbtn-close" id="win-close" title="关闭"><i class="codicon codicon-chrome-close"></i></button>
  </div>
</div>
<div id="main-row">
  <div id="sidebar">
    <div id="sidebar-head">
      <span class="title" id="sidebar-title">资源管理器</span>
      <button class="ibtn" id="btn-eye" title="文件树显示:半显示"><i class="codicon codicon-preview" id="eye-ico"></i></button>
      <button class="ibtn" id="btn-refresh-tree" title="刷新"><i class="codicon codicon-refresh"></i></button>
    </div>
    <div id="file-tree"></div>
  </div>
  <div id="sidebar-split"></div>
  <div id="editor-col">
    <div id="tabbar-row">
      <div id="tabbar"></div>
      <button class="ibtn tbtoggle hidden" id="btn-md-toggle" title="Markdown 阅读/源码(Ctrl+Shift+M)"><i class="codicon codicon-book"></i></button>
    </div>
    <div id="editor-host">
      <div id="monaco-host"></div>
      <div id="markdown-host" class="hidden"></div>
      <div id="designer-host" class="hidden"></div>
      <div id="welcome">
        <div class="wl-logo">玄铁铸造厂</div>
        <div class="wl-sub">玄铁语言官方 IDE · <span id="wl-ver">v1.0.0-dev.1</span> · 打开或新建一个工程,开始铸造</div>
        <div class="wl-btns">
          <button class="wlbtn" id="wl-open">打开文件夹</button>
          <button class="wlbtn" id="wl-new">新建工程</button>
        </div>
        <div class="wl-rec" id="wl-rec"></div>
      </div>
    </div>
    <div id="bottom-split"></div>
    <div id="bottom-panel">
      <div id="bottom-tabs">
        <button class="btab active" id="btab-term"><i class="codicon codicon-terminal"></i>终端</button>
        <button class="btab" id="btab-output"><i class="codicon codicon-output"></i>输出</button>
        <button class="btab" id="btab-build"><i class="codicon codicon-tools"></i>构建<i class="badge" id="badge-build" style="display:none"></i></button>
        <button class="btab" id="btab-problems"><i class="codicon codicon-warning"></i>问题<i class="badge count" id="badge-problems" style="display:none"></i></button>
        <div class="spacer"></div>
        <div id="term-session-bar"></div>
      </div>
      <div id="term-host"></div>
      <div id="output-host"></div>
      <div id="build-host"></div>
      <div id="problems-host"></div>
    </div>
  </div>
  <div id="ai-split"></div>
  <div id="ai-dock">
    <div id="ai-head">
      <span class="ai-title"><i class="codicon codicon-hubot"></i>FoundryCode</span>
      <span class="spacer"></span>
      <button class="ibtn" id="btn-ai-outline" title="对话大纲"><i class="codicon codicon-list-unordered"></i></button>
      <button class="ibtn" id="btn-ai-history" title="会话历史(当前工程)"><i class="codicon codicon-history"></i></button>
      <button class="ibtn" id="btn-ai-new" title="新建会话"><i class="codicon codicon-add"></i></button>
      <button class="ibtn" id="btn-ai-console" title="控制台(开发者模式)" style="display:none"><i class="codicon codicon-output"></i></button>
      <button class="ibtn" id="btn-ai-settings" title="管理 AI 提供商"><i class="codicon codicon-settings-gear"></i></button>
      <button class="ibtn" id="btn-ai-close" title="收起"><i class="codicon codicon-close"></i></button>
    </div>
    <div id="ai-flow">
      <div id="ai-body">
        <div id="ai-msgs"></div>
        <div id="ai-outline" style="display:none"></div>
        <button id="ai-scroll-bottom" title="回到底部" style="display:none"><i class="codicon codicon-arrow-down"></i></button>
      </div>
    <div id="ai-approvals"></div>
    <div id="ai-input-wrap">
      <div id="ai-drag" title="拖拽调整输入栏最大高度"></div>
      <div id="ai-input-box">
        <div id="ai-attach-bar" style="display:none"></div>
        <div id="ai-ref-chips" style="display:none"></div>
        <textarea id="ai-input" placeholder="询问玄铁或任何编程问题…(Enter 发送,Shift+Enter 换行)"></textarea>
        <div id="ai-toolbar">
          <button class="ai-tool" id="ai-attach-btn" title="添加图片/视频"><i class="codicon codicon-add"></i></button>
          <button class="ai-tool" id="ai-model-btn" title="选择模型与思考程度">玄铁AI<i class="codicon codicon-chevron-down"></i></button>
          <button class="ai-tool" id="ai-mode-btn" title="Agent 审批模式(对下一次发送生效)">变更前确认<i class="codicon codicon-chevron-down"></i></button>
          <button class="ai-tool" id="ai-agent-btn" title="Agent 模式:开启后可读写文件、执行命令,危险操作逐次审批"><i class="codicon codicon-hubot"></i></button>
          <span class="spacer"></span>
          <button id="btn-ai-send" title="发送(进行中点击=停止)"><i class="codicon codicon-send"></i></button>
        </div>
        <div id="ai-stats-bar" style="display:none">
          <span class="stat-item" id="stat-turn"></span>
          <span class="stat-item" id="stat-usage"></span>
          <span class="stat-item stat-right" id="stat-ctx" title="点击查看用量明细"></span>
        </div>
      </div>
    </div>
      <div id="ai-mask" style="display:none">
        <div id="ai-mask-icon" style="display:none"><i class="codicon codicon-hubot"></i></div>
        <div id="ai-mask-text"></div>
        <button class="mbtn primary" id="ai-mask-btn" style="display:none">重新连接</button>
      </div>
    </div>
  </div>
</div>
<div id="statusbar">
  <span class="sb-item" id="sb-project">未打开工程</span>
  <span class="sb-item sb-click" id="sb-lsp" title="双击重启 LSP" tabindex="0" role="button"><span class="dot pending"></span>LSP 未连接</span>
  <span class="sb-item sb-click" id="sb-preflight" style="display:none" title="双击查看校验详情"></span>
  <span class="spacer"></span>
  <span class="sb-item sb-click sb-update" id="sb-update" style="display:none"></span>
  <span class="sb-item sb-mode" id="sb-mode" style="display:none" title="以管理员权限运行"><i class="codicon codicon-shield"></i>管理员模式</span>
  <span class="sb-item sb-click" id="sb-encoding" title="文件编码:点击以其他编码重新打开或保存"></span>
  <span class="sb-item sb-cloud" id="sb-cloud" style="display:none" title="点击查看详情">未连接玄铁服务器</span>
  <span class="sb-item" id="sb-cursor">Ln 1, Col 1</span>
  <span class="sb-item" id="sb-lang">玄铁</span>
</div>
<div id="modal-root"><div class="overlay"></div></div>
<div id="ctx-root"></div>
<div id="toast-host"></div>
`;

function must(root: ParentNode, id: string): HTMLElement {
  const el = root.querySelector('#' + id);
  if (!(el instanceof HTMLElement)) {
    throw new Error(`布局缺元素 #${id}`);
  }
  return el;
}

export function buildLayout(root: HTMLElement): LayoutHandles {
  root.innerHTML = TEMPLATE;
  return {
    app: root,
    toolbar: must(root, 'toolbar'),
    sidebar: must(root, 'sidebar'),
    sidebarTitle: must(root, 'sidebar-title'),
    btnEye: must(root, 'btn-eye'),
    eyeIco: must(root, 'eye-ico'),
    btnRefreshTree: must(root, 'btn-refresh-tree'),
    treeHost: must(root, 'file-tree'),
    sidebarSplit: must(root, 'sidebar-split'),
    tabbar: must(root, 'tabbar'),
    btnMdToggle: must(root, 'btn-md-toggle') as HTMLButtonElement,
    markdownHost: must(root, 'markdown-host'),
    designerHost: must(root, 'designer-host'),
    monacoHost: must(root, 'monaco-host'),
    welcome: must(root, 'welcome'),
    welcomeRec: must(root, 'wl-rec'),
    bottomPanel: must(root, 'bottom-panel'),
    bottomSplit: must(root, 'bottom-split'),
    btabTerm: must(root, 'btab-term'),
    btabOutput: must(root, 'btab-output'),
    btabBuild: must(root, 'btab-build'),
    btabProblems: must(root, 'btab-problems'),
    badgeBuild: must(root, 'badge-build'),
    badgeProblems: must(root, 'badge-problems'),
    termSessionBar: must(root, 'term-session-bar'),
    termHost: must(root, 'term-host'),
    outputHost: must(root, 'output-host'),
    buildHost: must(root, 'build-host'),
    problemsHost: must(root, 'problems-host'),
    aiDock: must(root, 'ai-dock'),
    aiSplit: must(root, 'ai-split'),
    aiMsgs: must(root, 'ai-msgs'),
    aiRefChips: must(root, 'ai-ref-chips'),
    aiAttachBar: must(root, 'ai-attach-bar'),
    btnAiAttach: must(root, 'ai-attach-btn'),
    aiStatsBar: must(root, 'ai-stats-bar'),
    aiStatTurn: must(root, 'stat-turn'),
    aiStatUsage: must(root, 'stat-usage'),
    aiStatCtx: must(root, 'stat-ctx'),
    editorHost: must(root, 'editor-host'),
    aiInput: must(root, 'ai-input') as HTMLTextAreaElement,
    btnAiNew: must(root, 'btn-ai-new'),
    btnAiHistory: must(root, 'btn-ai-history'),
    btnAiSettings: must(root, 'btn-ai-settings'),
    btnAiClose: must(root, 'btn-ai-close'),
    btnAiSend: must(root, 'btn-ai-send'),
    aiModelBtn: must(root, 'ai-model-btn'),
    aiAgentBtn: must(root, 'ai-agent-btn'),
    aiModeBtn: must(root, 'ai-mode-btn'),
    aiApprovals: must(root, 'ai-approvals'),
    aiDrag: must(root, 'ai-drag'),
    btnAiOutline: must(root, 'btn-ai-outline'),
    aiOutline: must(root, 'ai-outline'),
    aiScrollBottom: must(root, 'ai-scroll-bottom'),
    aiConsoleBtn: must(root, 'btn-ai-console'),
    aiMask: must(root, 'ai-mask'),
    aiMaskText: must(root, 'ai-mask-text'),
    aiMaskBtn: must(root, 'ai-mask-btn'),
    aiBody: must(root, 'ai-body'),
    statusbar: must(root, 'statusbar'),
    menubarFileBtn: must(root, 'menu-btn-file'),
    menubarEditBtn: must(root, 'menu-btn-edit'),
    menubarViewBtn: must(root, 'menu-btn-view'),
    menubarBuildBtn: must(root, 'menu-btn-build'),
    menubarTermBtn: must(root, 'menu-btn-term'),
    menubarHelpBtn: must(root, 'menu-btn-help'),
    winMin: must(root, 'win-min'),
    winMax: must(root, 'win-max'),
    winMaxIco: must(root, 'win-max-ico'),
    winClose: must(root, 'win-close'),
    btnAccount: must(root, 'btn-account'),
    accountLabel: must(root, 'account-label'),
  };
}

function closeAllMenus(): void {
  document.querySelectorAll('.dropdown.open').forEach((d) => d.classList.remove('open'));
  document.querySelectorAll('.menu-btn.open').forEach((b) => b.classList.remove('open'));
}

// VSCode 式菜单栏:点击开合;开着时悬停另一个标题直接切换;点外部/Esc 收起。
// 菜单内容在每次打开时重建 —— 供动态子菜单(如「打开最近工程」)取最新数据。
function attachMenu(btn: HTMLElement, items: MenuItemDecl[], onAction: (act: string) => void): void {
  // 下拉挂在按钮自身(.menu-btn 为 relative 锚),避免落到未定位祖先
  const menu = document.createElement('div');
  menu.className = 'dropdown menudrop';

  const buildRows = (container: HTMLElement, list: MenuItemDecl[]): void => {
    for (const item of list) {
      if (item.act === 'sep') {
        container.appendChild(Object.assign(document.createElement('div'), { className: 'ctx-sep' }));
        continue;
      }
      const row = document.createElement('div');
      row.className = 'dd-item';
      const label = document.createElement('span');
      label.textContent = item.label;
      row.appendChild(label);
      // 子菜单:VSCode 式 `>` 悬停展开;内容可为函数(打开时求值,动态列表)
      if (item.submenu) {
        row.classList.add('has-sub');
        const chev = document.createElement('span');
        chev.className = 'dd-chev';
        chev.textContent = '›';
        row.appendChild(chev);
        const sub = document.createElement('div');
        sub.className = 'dd-sub dropdown menudrop';
        buildRows(sub, typeof item.submenu === 'function' ? item.submenu() : item.submenu);
        row.appendChild(sub);
        container.appendChild(row);
        continue;
      }
      if (item.shortcut) {
        const sc = document.createElement('span');
        sc.className = 'shortcut';
        sc.textContent = item.shortcut;
        row.appendChild(sc);
      }
      row.addEventListener('click', (e) => {
        e.stopPropagation();
        closeAllMenus();
        onAction(item.act);
      });
      container.appendChild(row);
    }
  };

  btn.appendChild(menu);

  const openFresh = (): void => {
    menu.innerHTML = '';
    buildRows(menu, items);
    menu.classList.add('open');
    btn.classList.add('open');
  };

  btn.addEventListener('click', (e) => {
    e.stopPropagation();
    const willOpen = !menu.classList.contains('open');
    closeAllMenus();
    if (willOpen) openFresh();
  });
  btn.addEventListener('mouseenter', () => {
    const anyOpen = document.querySelector('.menudrop.open');
    if (anyOpen && anyOpen !== menu) {
      closeAllMenus();
      openFresh();
    }
  });
}

// act === 'sep' 仅用于在声明里画分隔线,不会触发回调
export interface MenuItemDecl {
  act: string;
  label: string;
  shortcut?: string;
  /** 子菜单(VSCode 式 `>` 悬停展开):数组或函数(菜单每次打开时求值,供动态列表) */
  submenu?: MenuItemDecl[] | (() => MenuItemDecl[]);
}

export interface MenuDecl {
  btn: HTMLElement;
  items: MenuItemDecl[];
}

export function initMenus(menus: MenuDecl[], onAction: (act: string) => void): void {
  for (const m of menus) attachMenu(m.btn, m.items, onAction);
  document.addEventListener('click', (e) => {
    const anchor = (e.target as HTMLElement | null)?.closest('.menu-anchor, .menubar');
    if (!anchor) closeAllMenus();
  });
  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') closeAllMenus();
  });
}

// 自绘标题栏窗口控制:最小化/最大化还原/关闭;拖拽与双击由前端手动处理
// (不用 data-tauri-drag-region:macOS 上它把双击交给系统 zoom,目标不贴近整屏且与本项目
// 手动"铺满可用工作区"逻辑打架,故改为 startDragging 拖拽 + 双击手动切换)
export function initWindowControls(L: LayoutHandles): void {
  void (async () => {
    const { getCurrentWindow } = await import('@tauri-apps/api/window');
    const { invoke } = await import('@tauri-apps/api/core');
    const win = getCurrentWindow();
    // macOS 适配:系统 zoom 目标不贴近整屏,最大化/双击标题栏改走手动"铺满可用工作区/还原";
    // 最小化/关闭维持原实现(系统行为,功能正常)。Windows/Linux 行为不变。
    const isMac = navigator.userAgent.includes('Macintosh');

    const syncMaxIcon = (maxed: boolean): void => {
      L.winMaxIco.className = 'codicon ' + (maxed ? 'codicon-chrome-restore' : 'codicon-chrome-maximize');
      L.winMax.title = maxed ? '向下还原' : '最大化';
    };

    const toggleMax = (): void => {
      if (isMac) {
        // macOS:双击顶栏 = 单向"铺满当前桌面可用区域"(保留系统菜单栏与 Dock)。
        // Mac 无 Windows 式最大化,平铺即常态:Rust 侧 mac_maximize 已为单向
        // (总是铺满,不还原;窗口被移走后再双击也会重新铺满)。
        void invoke<boolean>('mac_maximize').then(syncMaxIcon).catch(() => undefined);
      } else {
        void win.toggleMaximize();
        window.setTimeout(() => {
          void win.isMaximized().then(syncMaxIcon);
        }, 120);
      }
    };

    L.winMin.addEventListener('click', () => void win.minimize());
    L.winMax.addEventListener('click', toggleMax);
    L.winClose.addEventListener('click', () => void win.close());
    // 标题栏拖拽 + 双击切换(左键):
    // 只有「非交互的标题栏空白区」才参与拖拽与双击判定;350ms 内两次落在空白区视为双击。
    // 按钮、菜单按钮、工具按钮、窗口控制以及展开后的下拉菜单(.dropdown/.menudrop/.dd-sub 等)
    // 一律属于交互控件——既不以它们为起点拖拽窗口,也不把它们与标题栏空白拼成一次双击
    // (否则点开菜单后立即点选项会被当成双击标题栏,触发最大化/还原并吞掉选项点击)。
    let lastDownAt = 0;
    let dblSuppressClick = false;
    const INTERACTIVE_SEL =
      'button, .menubar, a, input, select, textarea, .menu-anchor, .dropdown, .dd-item, .menudrop, .dd-sub, .has-sub, .ctx-menu, .winbtn';
    const isInteractive = (t: HTMLElement): boolean => !!t.closest(INTERACTIVE_SEL);
    L.toolbar.addEventListener('mousedown', (e) => {
      if (e.button !== 0) return;
      const t = e.target as HTMLElement;
      if (isInteractive(t)) {
        // 交互控件/下拉菜单不属于标题栏:清零双击计时,也不触发 startDragging
        lastDownAt = 0;
        return;
      }
      const now = Date.now();
      if (now - lastDownAt < 350) {
        lastDownAt = 0;
        dblSuppressClick = true;
        window.setTimeout(() => { dblSuppressClick = false; }, 400);
        e.preventDefault(); // 阻止双击选中文字
        toggleMax();
        return;
      }
      lastDownAt = now;
      void win.startDragging();
    });
    // 双击后的 click(第二次按下→抬起)不放行,避免误触发按钮单击动作
    L.toolbar.addEventListener('click', (e) => {
      if (dblSuppressClick) {
        // 只吞掉标题栏空白区的双击尾随 click;交互控件/下拉菜单的点击一律放行
        if (isInteractive(e.target as HTMLElement)) return;
        e.preventDefault();
        e.stopPropagation();
      }
    }, true);
    // WKWebView 双击选中在第一次按下即开始,selectstart 阶段拦截最可靠;
    // 但下拉菜单/交互控件内不拦截(它们不是标题栏,且可能承载可选文本/输入)
    L.toolbar.addEventListener('selectstart', (e) => {
      if (isInteractive(e.target as HTMLElement)) return;
      e.preventDefault();
    });
    void win.onResized(() => {
      if (isMac) {
        void invoke<boolean>('mac_maximized').then(syncMaxIcon).catch(() => undefined);
      } else {
        void win.isMaximized().then(syncMaxIcon);
      }
    });
    if (isMac) {
      void invoke<boolean>('mac_maximized').then(syncMaxIcon).catch(() => undefined);
      // macOS:系统红绿灯(overlay 标题栏)接管窗口控制 → 隐藏自绘 logo 与右上角
      // 三大金刚,工具栏左侧让出红绿灯区域(约 78px);Windows/Linux 保留自绘。
      document.querySelector<HTMLElement>('.titlebar-ico')?.style.setProperty('display', 'none');
      document.querySelector<HTMLElement>('#win-controls')?.style.setProperty('display', 'none');
      L.toolbar.style.setProperty('padding-left', '78px');
    } else {
      void win.isMaximized().then(syncMaxIcon);
    }
  })();
}

export function initSplitters(L: LayoutHandles, hooks?: { onAiWidth?(w: number): void }): void {
  let dragging: 'side' | 'bottom' | 'ai' | null = null;

  L.sidebarSplit.addEventListener('mousedown', (e) => {
    e.preventDefault();
    dragging = 'side';
  });
  L.bottomSplit.addEventListener('mousedown', (e) => {
    e.preventDefault();
    dragging = 'bottom';
  });
  L.aiSplit.addEventListener('mousedown', (e) => {
    e.preventDefault();
    dragging = 'ai';
  });
  window.addEventListener('mousemove', (e) => {
    if (dragging === 'side') {
      const w = Math.min(600, Math.max(140, e.clientX));
      document.documentElement.style.setProperty('--sidebar-w', w + 'px');
    } else if (dragging === 'ai') {
      // 右侧 dock:宽度 = 窗口右缘到光标的距离
      const w = Math.min(720, Math.max(260, window.innerWidth - e.clientX));
      document.documentElement.style.setProperty('--ai-w', w + 'px');
    } else if (dragging === 'bottom') {
      const h = Math.min(600, Math.max(80, window.innerHeight - e.clientY - 24));
      document.documentElement.style.setProperty('--bottom-h', h + 'px');
    }
  });
  window.addEventListener('mouseup', () => {
    if (dragging === 'ai' && hooks?.onAiWidth) {
      // 拖拽结束才落一次(不在 mousemove 里每帧写盘)
      const w = Math.min(800, Math.max(260, parseInt(getComputedStyle(document.documentElement).getPropertyValue('--ai-w'), 10) || 340));
      hooks.onAiWidth(w);
    }
    dragging = null;
  });

  // 铁铺下拉:点按钮开合,点别处收起
  const anchor = must(L.toolbar, 'tiepm-anchor');
  const menu = must(L.toolbar, 'menu-tiepm');
  must(L.toolbar, 'btn-tiepm').addEventListener('click', (e) => {
    e.stopPropagation();
    closeAllMenus();
    menu.classList.toggle('open');
  });
  document.addEventListener('click', (e) => {
    if (!anchor.contains(e.target as Node)) menu.classList.remove('open');
  });
}
