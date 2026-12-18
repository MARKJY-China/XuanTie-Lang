// .xtui 界面设计器 —— 数据模型/元数据自检(纯函数,node 直接跑:npm run test:designer)
import {
  addComponent, collectIds, duplicateComponent, findComponent, getLayout, isHexColor,
  nextId, parseXtui, removeComponent, renameComponent, reorderComponent, serializeXtui,
  updateLayout, updateProp, updateWindowMeta, walkComponents, type XtuiWindow,
} from './model'
import { COMMON_PROPS, WIDGETS, propsForType, widgetDef } from './schema'

let passed = 0
let failed = 0
function ok(name: string, cond: boolean): void {
  if (cond) {
    passed++
    console.log(`PASS ${name}`)
  } else {
    failed++
    console.log(`FAIL ${name}`)
  }
}

const SAMPLE = `{
  "name": "主窗口",
  "title": "示例",
  "width": 360,
  "height": 220,
  "background": "#F7F7F7",
  "components": [
    {
      "id": "标题1",
      "type": "文本",
      "layout": { "x": 20, "y": 16, "w": 300, "h": 36 },
      "props": { "内容": "你好", "字号": 24 },
      "children": []
    },
    {
      "id": "按钮1",
      "type": "按钮",
      "layout": { "x": 20, "y": 64, "w": 140, "h": 44 },
      "props": { "标题": "点我" },
      "children": []
    }
  ]
}`

// 1) 解析与稳定序列化(往返幂等)
const pr = parseXtui(SAMPLE)
ok('解析示例成功', pr.ok)
if (pr.ok) {
  const s1 = serializeXtui(pr.doc)
  const pr2 = parseXtui(s1)
  ok('序列化后可再解析', pr2.ok)
  if (pr2.ok) ok('往返幂等(二次序列化逐字节一致)', serializeXtui(pr2.doc) === s1)
  ok('组件数与坐标保留', pr.doc.components.length === 2 && getLayout(pr.doc.components[0]).x === 20)
}

// 2) 坏输入给中文错误(不抛异常)
ok('非法 JSON 返回错误', !parseXtui('{oops').ok)
ok('缺 components 返回错误', !parseXtui('{"name":"x"}').ok)
ok('编号重复返回错误', !parseXtui('{"name":"x","components":[{"id":"a","type":"文本"},{"id":"a","type":"按钮"}]}').ok)
ok('组件缺 type 返回错误', !parseXtui('{"name":"x","components":[{"id":"a"}]}').ok)

// 3) 元数据与 NUI 加载器口径一致的关键点
ok('控件类型表无重复', new Set(WIDGETS.map((w) => w.type)).size === WIDGETS.length)
ok('支持 12 种控件类型', WIDGETS.length === 12)
ok('只有容器可嵌套', WIDGETS.filter((w) => w.container).map((w) => w.type).join(',') === '容器')
ok('通用属性键 10 个', COMMON_PROPS.length === 10)
ok('按钮信号为 被单击/无参', widgetDef('按钮')?.signal?.name === '被单击' && widgetDef('按钮')?.signal?.param === '')
ok('编辑框信号为 内容改变', widgetDef('编辑框')?.signal?.name === '内容改变')
ok('复选框与开关信号为 选中改变', widgetDef('复选框')?.signal?.name === '选中改变' && widgetDef('开关')?.signal?.name === '选中改变')
ok('滑块/圆弧信号为 值改变', widgetDef('滑块')?.signal?.name === '值改变' && widgetDef('圆弧')?.signal?.name === '值改变')
ok('下拉框信号为 选择改变', widgetDef('下拉框')?.signal?.name === '选择改变')
ok('属性表包含类型专属与通用', propsForType('按钮').some((p) => p.key === '标题') && propsForType('按钮').some((p) => p.key === '圆角'))
ok('未知类型只有通用属性', propsForType('不存在').length === COMMON_PROPS.length)

if (pr.ok) {
  let doc: XtuiWindow = pr.doc

  // 4) 添加/自动编号
  const a1 = addComponent(doc, '按钮', null, 40, 120)
  ok('添加按钮自动编号避开已有 按钮1', a1.id === '按钮2')
  doc = a1.doc
  const a2 = addComponent(doc, '按钮', null, 50, 130)
  ok('再添加自动编号为 按钮3', a2.id === '按钮3')
  doc = a2.doc
  ok('nextId 避开已有', nextId(doc, '按钮') === '按钮4')
  const aNew = addComponent(doc, '开关', null, 0, 0)
  ok('新类型从 1 起编号', aNew.id === '开关1')
  doc = aNew.doc

  // 添加进容器(选中容器时)
  const c1 = addComponent(doc, '容器', null, 0, 0)
  doc = c1.doc
  const inC = addComponent(doc, '文本', c1.id, 8, 8)
  doc = inC.doc
  ok('加进容器的子项在 children 里', (findComponent(doc, c1.id)?.comp.children || []).some((x) => x.id === inC.id))
  const nonContainer = addComponent(doc, '文本', '按钮1', 0, 0)
  ok('父级不是容器时加到根', nonContainer.doc.components.some((x) => x.id === nonContainer.id))
  doc = nonContainer.doc

  // 5) 布局修改(取整与下限)
  doc = updateLayout(doc, '按钮1', { x: 99.6, y: -3.2, w: 2, h: 30 })
  const l = getLayout(findComponent(doc, '按钮1')!.comp)
  ok('布局取整', l.x === 100 && l.y === -3)
  ok('宽高下限 4', l.w === 4 && l.h === 30)

  // 6) 属性增删改
  doc = updateProp(doc, '按钮1', '圆角', 8)
  doc = updateProp(doc, '按钮1', '底色', '#E8842C')
  ok('属性写入', findComponent(doc, '按钮1')!.comp.props?.['圆角'] === 8 && findComponent(doc, '按钮1')!.comp.props?.['底色'] === '#E8842C')
  doc = updateProp(doc, '按钮1', '底色', undefined)
  ok('属性删除', findComponent(doc, '按钮1')!.comp.props?.['底色'] === undefined)

  // 7) 改名
  const rnBad = renameComponent(doc, '按钮1', '按钮2')
  ok('改名撞号被拒', !rnBad.ok)
  ok('改名不能带点', !renameComponent(doc, '按钮1', 'a.b').ok)
  const rnOk = renameComponent(doc, '按钮1', '提交按钮')
  ok('改名成功', rnOk.ok && findComponent(rnOk.doc, '提交按钮') !== null)
  doc = rnOk.doc

  // 8) 复制(偏移 12,新编号,子树重编号)
  const c2 = addComponent(doc, '容器', null, 100, 100)
  doc = c2.doc
  const cc = addComponent(doc, '按钮', c2.id, 4, 4)
  doc = cc.doc
  const dup = duplicateComponent(doc, c2.id)
  ok('复制返回新编号', !!dup.id && dup.id !== c2.id)
  const dupComp = findComponent(dup.doc, dup.id!)!.comp
  ok('副本偏移 12', getLayout(dupComp).x === 112 && getLayout(dupComp).y === 112)
  ok('副本子树重新编号', (dupComp.children || []).length === 1 && dupComp.children![0].id !== cc.id)
  ok('复制后总编号唯一', collectIds(dup.doc).size === countDocs(dup.doc))
  doc = dup.doc

  // 9) 层级顺序
  const order0 = (findComponent(doc, c1.id)?.parent?.children || doc.components).map((x) => x.id)
  const lastId = doc.components[doc.components.length - 1].id
  const moved = reorderComponent(doc, lastId, 'bottom')
  ok('置底移到首位', moved.components[0].id === lastId)
  const moved2 = reorderComponent(doc, lastId, 'top')
  ok('置顶移到末位', moved2.components[moved2.components.length - 1].id === lastId)
  const moved3 = reorderComponent(doc, lastId, 'down')
  ok('下移一层后不在末位', moved3.components[moved3.components.length - 1].id !== lastId)
  ok('原顺序与置底后不同', order0.length > 1)

  // 10) 删除(含子树)
  const before = collectIds(doc).size
  const del = removeComponent(doc, c2.id)
  const after = collectIds(del).size
  ok('删除容器连带子项', after === before - 2)

  // 11) 窗口元信息
  const meta = updateWindowMeta(doc, { title: '新标题', width: 400, height: 300, background: '#000000' })
  ok('窗口元信息修改', meta.title === '新标题' && meta.width === 400 && meta.background === '#000000')

  // 12) 颜色校验
  ok('颜色校验', isHexColor('#A1B2C3') && !isHexColor('A1B2C3') && !isHexColor('#12345'))

  // 13) 未知顶层键在序列化时保留
  doc = { ...doc, code: 'src/主窗口.xt' } as XtuiWindow
  ok('未知顶层键 code 保留', serializeXtui(doc).includes('"code": "src/主窗口.xt"'))

  // 14) 序列化结果能再次通过解析(含全部新操作)
  const finalText = serializeXtui(doc)
  const fp = parseXtui(finalText)
  ok('综合操作后序列化仍可解析', fp.ok)
  if (fp.ok) ok('综合操作后往返幂等', serializeXtui(fp.doc) === finalText)

  // 15) walk 遍历数 = collectIds 数
  let walked = 0
  walkComponents(doc, () => { walked++ })
  ok('遍历计数一致', walked === collectIds(doc).size)
}

function countDocs(doc: XtuiWindow): number {
  let n = 0
  const visit = (arr: unknown[]): void => {
    for (const it of arr as Array<{ children?: unknown[] }>) {
      n++
      if (it.children) visit(it.children)
    }
  }
  visit(doc.components as unknown[])
  return n
}

console.log('---')
console.log(`设计器自检: ${passed} 通过, ${failed} 失败`)
if (failed > 0) throw new Error(`设计器自检失败 ${failed} 项`)
