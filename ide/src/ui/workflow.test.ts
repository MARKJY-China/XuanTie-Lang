// IDE 工作流纯逻辑单测:标签拖拽排序、API 文档书成员键、@允许 合并。
// 运行:npm run test:workflow (esbuild 打包后用 node 执行)。
import { dropTargetByX, moveTab, type TabRect } from './tab-order';
import { methodEntryKey, pickMethodTarget } from './docs-nav';
import { mergeAllowAnnotation } from '../lsp/warning-ignore';
import { formatHoverContent } from '../lsp/hover-format';
import { METHOD_DOCS } from '../docs/api-docs.generated';

let pass = 0;
let fail = 0;
function eq(name: string, actual: unknown, expected: unknown): void {
  const a = JSON.stringify(actual);
  const b = JSON.stringify(expected);
  if (a === b) {
    pass++;
    console.log(`PASS ${name}`);
  } else {
    fail++;
    console.log(`FAIL ${name}\n  actual  = ${a}\n  expected= ${b}`);
  }
}
function ok(name: string, cond: boolean, detail = ''): void {
  if (cond) {
    pass++;
    console.log(`PASS ${name}`);
  } else {
    fail++;
    console.log(`FAIL ${name}${detail ? ` (${detail})` : ''}`);
  }
}

// ---------- 标签拖拽排序 ----------
const tabOrder = ['a', 'b', 'c', 'd'];
eq('moveTab: 末尾拖到最前', moveTab(tabOrder, 'd', 'a'), ['d', 'a', 'b', 'c']);
eq('moveTab: 最前拖到末尾', moveTab(tabOrder, 'a', null), ['b', 'c', 'd', 'a']);
eq('moveTab: 移到指定标签前', moveTab(tabOrder, 'a', 'c'), ['b', 'a', 'c', 'd']);
eq('moveTab: 拖到自身前不变', moveTab(tabOrder, 'b', 'b'), tabOrder);
eq('moveTab: 未知路径不变', moveTab(tabOrder, 'x', 'a'), tabOrder);
eq('moveTab: 不改原数组', tabOrder, ['a', 'b', 'c', 'd']);
const rects: Record<string, TabRect> = {
  a: { left: 0, right: 100 },
  b: { left: 100, right: 200 },
  c: { left: 200, right: 300 },
  d: { left: 300, right: 400 },
};
const rectOf = (p: string): TabRect | null => rects[p] ?? null;
eq('dropTargetByX: 指针在 b 中点左侧 → b 前', dropTargetByX(tabOrder, 'a', 120, rectOf), 'b');
eq('dropTargetByX: 指针在 d 中点右侧 → 末尾', dropTargetByX(tabOrder, 'a', 390, rectOf), null);
eq('dropTargetByX: 排除被拖标签', dropTargetByX(tabOrder, 'd', 10, rectOf), 'a');

// ---------- API 文档书成员键 ----------
const nav = METHOD_DOCS.filter((m) => m.group === '语言内建' || m.group === '库 API').map((m) => ({
  ...m,
  key: methodEntryKey(m),
}));
const uniq = new Set(nav.map((m) => m.key));
eq('成员键唯一(语言内建 + 库 API)', uniq.size, nav.length);
const lengths = nav.filter((m) => m.name === '长度');
const byteLen = lengths.find((m) => m.receiver === '字节');
const arrayLen = lengths.find((m) => m.receiver === '数组');
const dictLen = lengths.find((m) => m.receiver === '字典');
ok('存在同名成员 数组/字节/字典.长度', !!byteLen && !!arrayLen && !!dictLen);
if (byteLen && arrayLen && dictLen) {
  ok('同名成员键互不相同', new Set([byteLen.key, arrayLen.key, dictLen.key]).size === 3);
  eq('点击字节组只选字节.长度', pickMethodTarget(nav, '长度', byteLen.key), byteLen.key);
  eq('点击数组组只选数组.长度', pickMethodTarget(nav, '长度', arrayLen.key), arrayLen.key);
  eq('无组上下文只回退首个候选', pickMethodTarget(nav, '长度'), lengths[0].key);
  eq('无效 targetKey 只回退首个候选', pickMethodTarget(nav, '长度', 'method:no-such'), lengths[0].key);
}
eq('不存在的成员返 null', pickMethodTarget(nav, '__不存在__'), null);

// ---------- @允许 合并 ----------
eq('无上一行 @允许 → null', mergeAllowAnnotation('设 x = 1', 'W001'), null);
eq('空 @允许 加码', mergeAllowAnnotation('    @允许()', 'W001'), '    @允许(W001)');
eq('已有 @允许 合并新码', mergeAllowAnnotation('    @允许(W002)', 'W001'), '    @允许(W002, W001)');
eq('已含目标码保持原样', mergeAllowAnnotation('@允许(W001, W002)', 'W001'), '@允许(W001, W002)');
eq('保留缩进与行尾注释', mergeAllowAnnotation('  @允许(W001)  # keep', 'W004'), '  @允许(W001, W004)  # keep');
eq('中文逗号旧注解也合并(规范为英文逗号)', mergeAllowAnnotation('@允许(W001，W002)', 'W003'), '@允许(W001, W002, W003)');

// ---------- 悬浮提示自动格式识别 ----------
const moduleDoc = `**模块 结构**

// 结构.xt — 玄铁数据结构库 v1.0.1
// 纯玄铁实现：栈、队列、双端队列、链表、二叉堆、二叉搜索树、集合、LRU 缓存。
//
// 用法:
//   引 "结构" 予 S
//   设 栈 = 造 S.栈()
//   栈.压入(1) ; 栈.压入(2)
//   示(栈.取出().值)                 // 2
//
//   设 堆 = 造 S.二叉堆(函(a, b) { 返 a - b })   // 比较结果 < 0 者优先（此处为最小堆）
//   堆.压入(3) ; 堆.压入(1) ; 示(堆.取出().值)   // 1
//
// 约定:
//   * 每个容器都是 \`型\`，用 \`造 <别名>.<类型名>(...)\` 实例化（如 \`造 S.栈()\`）；构造参数写在各 \`造\` 的注释里。
//   * 空容器上的 取出/出队/查看 一律返回 \`结果\`（失败容器 + 中文原因），不静默返回空值。
//   * 集合的键依赖字典键，元素须为 整/字/布尔 这类可作键的值；数组、字典作元素会报运行时错误。
//   * 复杂度写在每个方法注释里；链表/LRU 的部分操作是 O(n)，不要当 O(1) 用。`;
const fmtModule = formatHoverContent(moduleDoc, 'markdown');
eq('模块注释识别为 comment-doc', fmtModule.detected, 'comment-doc');
ok('保留模块页头', fmtModule.value.includes('**模块 结构**'));
ok('库名行转标题', fmtModule.value.includes('### 结构.xt — 玄铁数据结构库 v1.0.1'));
ok('用法小节转标题', fmtModule.value.includes('#### 用法'));
ok('用法代码转围栏代码块', fmtModule.value.includes('```xuantie\n引 "结构" 予 S'));
ok('代码行内注释保留', fmtModule.value.includes('示(栈.取出().值)                 // 2'));
ok('约定小节转标题', fmtModule.value.includes('#### 约定'));
ok('约定星号列表转 Markdown 列表', fmtModule.value.includes('- 每个容器都是 `型`'));
ok('不再残留原始注释前缀', !fmtModule.value.includes('// 结构.xt') && !fmtModule.value.includes('//   *'));

const fnDoc = `// 取出：取走并返回栈顶值。
//
// 返回: 结果 — 成功时 .值 为栈顶值；栈空时 失败("栈为空: 取出")
//
// 参数 比较函: 函数 — 接收两个元素，返回负数表示第一个更优先
// 复杂度: O(log n)`;
const fmtFn = formatHoverContent(fnDoc);
eq('函数注释识别为 comment-doc', fmtFn.detected, 'comment-doc');
ok('函数说明保留', fmtFn.value.includes('取出：取走并返回栈顶值。'));
ok('返回字段转粗体', fmtFn.value.includes('**返回**：结果 — 成功时 .值 为栈顶值'));
ok('参数字段转列表', fmtFn.value.includes('- **参数** 比较函：函数 — 接收两个元素'));
ok('复杂度字段转粗体', fmtFn.value.includes('**复杂度**：O(log n)'));

const fencedDoc = `// ## 示例
// \`\`\`xuantie
// 设 x = 1 // 行内注释保留
// \`\`\`
// * 条目一`;
const fmtFenced = formatHoverContent(fencedDoc);
ok('注释里的围栏代码保留', fmtFenced.value.includes('```xuantie') && fmtFenced.value.includes('设 x = 1 // 行内注释保留'));
ok('注释里的标题/列表识别', fmtFenced.value.includes('#### 示例') && fmtFenced.value.includes('- 条目一'));

const existingDef = `**函 取出** —— 声明于第 26 行

\`\`\`xuantie
// 取出：取走并返回栈顶值。
函 取出() {
    返 1
}
\`\`\``;
const fmtDef = formatHoverContent(existingDef, 'markdown');
eq('已有 Markdown 定义预览原样保留', fmtDef.value, existingDef);
eq('已有 Markdown 检测为 markdown', fmtDef.detected, 'markdown');

const kwDoc = '**设** —— 声明变量:`设 名 = 值`';
const fmtKw = formatHoverContent(kwDoc, 'markdown');
eq('关键字文档原样保留', fmtKw.value, kwDoc);
eq('关键字文档检测为 markdown', fmtKw.detected, 'markdown');

const multiMethod = `**数组.追加**

\`数组.追加(值)\`

尾部追加一个元素

---

**字节.追加**

\`字节.追加(字节值)\`

尾部追加一个字节`;
const fmtMulti = formatHoverContent(multiMethod, 'markdown');
eq('多实现方法悬浮原样保留', fmtMulti.value, multiMethod);
eq('多实现方法悬浮检测为 markdown', fmtMulti.detected, 'markdown');

const plain = formatHoverContent('普通说明\n第二行 *不强调*');
eq('无格式文本检测为 plaintext', plain.detected, 'plaintext');
ok('纯文本保留换行', plain.value.includes('普通说明  \n第二行'));
ok('纯文本转义 Markdown 控制符', plain.value.includes('\\*不强调\\*'));

console.log(`\n== workflow tests: ${pass} passed, ${fail} failed ==`);
if (fail > 0) throw new Error(`workflow tests failed: ${fail}`);
