// 警告行级抑制 @允许(Wxxx) 的纯逻辑:与已有 @允许(...) 合并,避免连续两行注解互相覆盖。
// 编译器语法分析只支持单层 @允许(内层解析后清除抑制列表),LSP 取允许表也只认紧跟目标行的
// 完整注解;因此新增忽略码必须合并进上一行已有的 @允许(...),不能叠放两行。
export const ALLOW_LINE_RE = /^(\s*)@允许\(([^)]*)\)(\s*(?:#.*)?)$/;

export function mergeAllowAnnotation(prevText: string, code: string): string | null {
  const m = ALLOW_LINE_RE.exec(prevText);
  if (!m) return null;
  const codes = m[2]
    .split(/[,，]/)
    .map((s) => s.trim())
    .filter(Boolean);
  if (codes.includes(code)) return prevText;
  return `${m[1]}@允许(${[...codes, code].join(', ')})${m[3] ?? ''}`;
}
