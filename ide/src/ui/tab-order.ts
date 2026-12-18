// 标签页拖拽排序的纯逻辑(可单测):DOM 操作留在 TabManager 里。
export interface TabRect {
  left: number;
  right: number;
}

/**
 * 把 path 移到 beforePath 之前;beforePath 为 null/自身/不在列表则移到末尾。
 * 返回新数组,不修改输入。
 */
export function moveTab(
  order: readonly string[],
  path: string,
  beforePath: string | null,
): string[] {
  if (!order.includes(path)) return [...order];
  if (beforePath === path) return [...order];
  const next = order.filter((p) => p !== path);
  if (beforePath === null || !next.includes(beforePath)) {
    next.push(path);
    return next;
  }
  next.splice(next.indexOf(beforePath), 0, path);
  return next;
}

/**
 * 根据指针 x 与各标签矩形,找出拖拽标签应插到哪个标签之前。
 * 规则:插到第一个「指针在其水平中点左侧」的标签之前;都不满足则返回 null(末尾)。
 * 被拖拽标签自身不参与比较。
 */
export function dropTargetByX(
  order: readonly string[],
  dragPath: string,
  x: number,
  rectOf: (path: string) => TabRect | null,
): string | null {
  for (const p of order) {
    if (p === dragPath) continue;
    const r = rectOf(p);
    if (!r) continue;
    if (x < r.left + (r.right - r.left) / 2) return p;
  }
  return null;
}
