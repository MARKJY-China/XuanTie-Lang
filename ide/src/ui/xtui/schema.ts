// .xtui 界面设计器 —— 控件类型与属性元数据
// 与运行时 NUI 加载器(lib/NUI/NUI.xt 的 _建组件 / _通用属性键 / _加类型属性键)一一对应:
// 设计器只产出加载器认识的控件类型与属性键;加载器遇到未知键会报错退出。

export type PropKind = 'text' | 'number' | 'color' | 'bool' | 'options';

export interface PropDef {
  key: string;
  kind: PropKind;
  label: string;
}

export interface SignalDef {
  /** 信号名(拼进处理函名: 窗口名.组件id.信号名) */
  name: string;
  /** 处理函第 2 个实参的形参名;无参事件为空串 */
  param: string;
}

export interface WidgetDef {
  type: string;
  group: '容器' | '基础' | '输入' | '展示';
  /** @vscode/codicons 类名 */
  icon: string;
  container?: boolean;
  defaultW: number;
  defaultH: number;
  defaultProps: Record<string, unknown>;
  ownProps: PropDef[];
  signal?: SignalDef;
}

// 所有控件通用的属性(与 NUI 加载器 _通用属性键 一致)
export const COMMON_PROPS: PropDef[] = [
  { key: '底色', kind: 'color', label: '底色' },
  { key: '字色', kind: 'color', label: '字色' },
  { key: '圆角', kind: 'number', label: '圆角' },
  { key: '边框宽', kind: 'number', label: '边框宽' },
  { key: '边框色', kind: 'color', label: '边框色' },
  { key: '内边距', kind: 'number', label: '内边距' },
  { key: '字号', kind: 'number', label: '字号' },
  { key: '可见', kind: 'bool', label: '可见' },
  { key: '禁用', kind: 'bool', label: '禁用' },
  { key: '可点击', kind: 'bool', label: '可点击' },
]

// 控件类型表(顺序即组件盘与右键「添加」菜单里的展示顺序)
export const WIDGETS: WidgetDef[] = [
  {
    type: '容器', group: '容器', icon: 'codicon-layout', container: true,
    defaultW: 200, defaultH: 120, defaultProps: {}, ownProps: [],
  },
  {
    type: '文本', group: '基础', icon: 'codicon-symbol-string',
    defaultW: 120, defaultH: 32, defaultProps: { 内容: '文本', 字号: 16 },
    ownProps: [{ key: '内容', kind: 'text', label: '内容' }],
  },
  {
    type: '按钮', group: '基础', icon: 'codicon-debug-stackframe-dot',
    defaultW: 120, defaultH: 44, defaultProps: { 标题: '按钮', 圆角: 6 },
    ownProps: [{ key: '标题', kind: 'text', label: '标题' }],
    signal: { name: '被单击', param: '' },
  },
  {
    type: '编辑框', group: '输入', icon: 'codicon-edit',
    defaultW: 200, defaultH: 44, defaultProps: { 内容: '', 提示: '' },
    ownProps: [
      { key: '内容', kind: 'text', label: '内容' },
      { key: '提示', kind: 'text', label: '提示' },
    ],
    signal: { name: '内容改变', param: '新内容' },
  },
  {
    type: '复选框', group: '输入', icon: 'codicon-checklist',
    defaultW: 120, defaultH: 28, defaultProps: { 文本: '复选框', 选中: false },
    ownProps: [
      { key: '文本', kind: 'text', label: '文本' },
      { key: '选中', kind: 'bool', label: '选中' },
    ],
    signal: { name: '选中改变', param: '状态' },
  },
  {
    type: '开关', group: '输入', icon: 'codicon-toggle',
    defaultW: 56, defaultH: 32, defaultProps: { 选中: false },
    ownProps: [{ key: '选中', kind: 'bool', label: '选中' }],
    signal: { name: '选中改变', param: '状态' },
  },
  {
    type: '滑块', group: '输入', icon: 'codicon-graph-line',
    defaultW: 160, defaultH: 20, defaultProps: { 值: 50, 最小: 0, 最大: 100 },
    ownProps: [
      { key: '值', kind: 'number', label: '值' },
      { key: '最小', kind: 'number', label: '最小' },
      { key: '最大', kind: 'number', label: '最大' },
    ],
    signal: { name: '值改变', param: '值' },
  },
  {
    type: '下拉框', group: '输入', icon: 'codicon-list-tree',
    defaultW: 160, defaultH: 44, defaultProps: { 选项: ['选项 1', '选项 2', '选项 3'], 选中序号: 0 },
    ownProps: [
      { key: '选项', kind: 'options', label: '选项(每行一个)' },
      { key: '选中序号', kind: 'number', label: '选中序号' },
    ],
    signal: { name: '选择改变', param: '序号' },
  },
  {
    type: '进度条', group: '展示', icon: 'codicon-loading',
    defaultW: 160, defaultH: 16, defaultProps: { 值: 0, 最小: 0, 最大: 100 },
    ownProps: [
      { key: '值', kind: 'number', label: '值' },
      { key: '最小', kind: 'number', label: '最小' },
      { key: '最大', kind: 'number', label: '最大' },
    ],
  },
  {
    type: '圆弧', group: '展示', icon: 'codicon-circle-outline',
    defaultW: 100, defaultH: 100, defaultProps: { 值: 50 },
    ownProps: [{ key: '值', kind: 'number', label: '值' }],
    signal: { name: '值改变', param: '值' },
  },
  {
    type: '指示灯', group: '展示', icon: 'codicon-circle-filled',
    defaultW: 24, defaultH: 24, defaultProps: {},
    ownProps: [],
  },
  {
    type: '加载指示器', group: '展示', icon: 'codicon-sync',
    defaultW: 40, defaultH: 40, defaultProps: {},
    ownProps: [],
  },
]

export function widgetDef(type: string): WidgetDef | undefined {
  return WIDGETS.find((w) => w.type === type)
}

/** 某控件类型可用的全部属性键:通用 + 类型专属(顺序即属性面板展示顺序) */
export function propsForType(type: string): PropDef[] {
  const def = widgetDef(type)
  return def ? [...def.ownProps, ...COMMON_PROPS] : [...COMMON_PROPS]
}

export const WIDGET_GROUPS: Array<WidgetDef['group']> = ['容器', '基础', '输入', '展示']

/** 窗口背景默认色(与 NUI 文档/示例一致) */
export const DEFAULT_BACKGROUND = '#F7F7F7'
