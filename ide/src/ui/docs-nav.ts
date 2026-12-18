// API 文档书侧栏成员的唯一键与目标选择(纯逻辑,可单测)。
// 同名成员(如 数组/字节/字典/字符串 的「长度」)必须按「组/页面/接收者/成员/签名」区分,
// 不能只用成员名作 key——否则点击一个会同时选中并展开其他组的同名成员(issue 见 docs-book)。
export interface MethodKeyEntry {
  group: string;
  pageId: string;
  receiver: string;
  name: string;
  signature: string;
}

export function methodEntryKey(e: MethodKeyEntry): string {
  return `method:${e.group}|${e.pageId}|${e.receiver}.${e.name}|${e.signature}`;
}

/**
 * 选择应高亮的成员键:
 * - 指定了 targetKey 且它在候选里 → 精确选中该成员(点击侧栏某组);
 * - 否则只回退到该成员名的第一个候选(Ctrl+点击/深链 method:<名> 无组上下文);
 * - 无同名候选 → null。
 */
export function pickMethodTarget(
  entries: readonly (MethodKeyEntry & { key?: string })[],
  name: string,
  targetKey?: string | null,
): string | null {
  const keyOf = (e: MethodKeyEntry & { key?: string }): string => e.key ?? methodEntryKey(e);
  const matching = entries.filter((e) => e.name === name);
  if (targetKey) {
    const hit = matching.find((e) => keyOf(e) === targetKey);
    if (hit) return targetKey;
  }
  return matching.length > 0 ? keyOf(matching[0]) : null;
}
