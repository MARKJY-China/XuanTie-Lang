// IDE 工作流纯逻辑单测:标签拖拽排序、API 文档书成员键、@允许 合并。
// 运行:npm run test:workflow (esbuild 打包后用 node 执行)。
import { dropTargetByX, moveTab, type TabRect } from './tab-order';
import { methodEntryKey, pickMethodTarget } from './docs-nav';
import { mergeAllowAnnotation } from '../lsp/warning-ignore';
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

console.log(`\n== workflow tests: ${pass} passed, ${fail} failed ==`);
if (fail > 0) throw new Error(`workflow tests failed: ${fail}`);
