// 悬浮提示内容自动识别与 Markdown 归一化(纯逻辑,可单测)。
//
// 背景:LSP 悬停的「库说明/定义预览」常直接拼源码注释(如 `// 结构.xt — …` 的连续行),
// Monaco 把整段当普通段落显示,换行被折叠、`用法:`/`*` 等也不成结构。这里不依赖 LSP
// 返回的 kind,而是按内容自动识别:
//   - comment-doc:连续 `//` 注释块 → 去注释前缀,还原标题/小节/代码块/列表/返回/参数;
//   - markdown:已有标题/围栏代码/粗体/行内代码/列表/链接/表格 → 原样保留(代码围栏内不处理);
//   - plaintext:无 Markdown 结构 → 转义控制字符并保留换行,避免被误渲染成标题/强调。
export type HoverFormat = 'markdown' | 'comment-doc' | 'plaintext';

export interface HoverFormatResult {
  value: string;
  detected: HoverFormat;
}

const COMMENT_RE = /^\s*\/\/\/?(.*)$/;
const FENCE_RE = /^\s*(`{3,}|~{3,})/;
const LIST_RE = /^\s*[*\-+•]\s+(.*)$/;
const ORDERED_RE = /^\s*\d+[.)、]\s+/;
const SECTION_LABEL_RE = /^([\p{L}\p{N}_][\p{L}\p{N}_ ／/]{0,15})[:：]$/u;
const BOLD_FIELD_RE = /^(返回|复杂度|说明|注意|示例|版本|依赖|作者|接口|返回值|Returns?|Complexity|Notes?|Example)[:：]\s*(.+)$/iu;
const PARAM_RE = /^参数\s+(.+?)[:：]\s*(.*)$/u;
const DECOR_HEADING_RE = /^[─━═\-—]{2,}\s*(.+?)\s*[─━═\-—]{2,}$/u;

function stripCommentLine(raw: string): string {
  const m = COMMENT_RE.exec(raw);
  if (!m) return raw;
  // 只去掉注释符后紧跟的一个空格,保留作者用于代码块的缩进
  return m[1].startsWith(' ') ? m[1].slice(1) : m[1];
}

function trimBlank(lines: string[]): string[] {
  let a = 0;
  let b = lines.length;
  while (a < b && lines[a].trim() === '') a++;
  while (b > a && lines[b - 1].trim() === '') b--;
  return lines.slice(a, b);
}

function dedentCode(lines: string[]): string[] {
  const nonEmpty = lines.filter((l) => l.trim() !== '');
  const min = nonEmpty.length
    ? Math.min(...nonEmpty.map((l) => (/^\s*/.exec(l)?.[0].length ?? 0)))
    : 0;
  return lines.map((l) => (l.trim() === '' ? '' : l.slice(min)));
}

/** 代码注释里一行是否像代码(用于「用法」等小节与缩进行判定)。 */
function looksLikeCode(s: string): boolean {
  const t = s.trim();
  if (!t) return false;
  if (/^(?:引|设|常|函|型|造|示|返|若|抑|否|当|遍历|执|输|断|续|尝试|捕捉|终)\s/.test(t)) return true;
  // 注意不要把引号/反斜杠当代码信号:中文说明里常出现 `"\"`/`"\\server\share"` 这类字面量
  if (/[=(){}\[\];]/.test(t)) return true;
  if (/[A-Za-z_\u4e00-\u9fff][\w\u4e00-\u9fff]*\.[\u4e00-\u9fffA-Za-z_]/.test(t)) return true;
  if (/^(?:如果|当|遍历)\b/.test(t)) return true;
  return false;
}

function isCodeLine(line: string, section: string, mode: 'para' | 'bullets' | 'code' | ''): boolean {
  const inCodeSection = /^(?:用法|示例|例子|代码|Usage|Example)$/iu.test(section);
  const indented = /^(?: {2,}|\t)/.test(line);
  if (!indented) return inCodeSection && looksLikeCode(line);
  if (mode === 'code') return true;
  return inCodeSection || looksLikeCode(line);
}

// 把连续 `//` 注释(已剥掉前缀)转为 Markdown。
function commentBlockToMarkdown(input: string[]): string {
  const lines = trimBlank(input);
  if (lines.length === 0) return '';
  const out: string[] = [];
  let para: string[] = [];
  let bullets: string[] = [];
  let code: string[] = [];
  let mode: 'para' | 'bullets' | 'code' | '' = '';
  let section = '';

  const flushPara = (): void => {
    if (para.length) {
      out.push(para.join('  \n'));
      para = [];
    }
    if (mode === 'para') mode = '';
  };
  const flushBullets = (): void => {
    if (bullets.length) {
      out.push(bullets.join('\n'));
      bullets = [];
    }
    if (mode === 'bullets') mode = '';
  };
  const flushCode = (): void => {
    if (code.length) {
      out.push('```xuantie\n' + dedentCode(code).join('\n').replace(/\n+$/, '') + '\n```');
      code = [];
    }
    if (mode === 'code') mode = '';
  };
  const flush = (): void => {
    flushPara();
    flushBullets();
    flushCode();
  };

  let start = 0;
  // 首行若是「文件/库名 — 说明」形态,作为标题;其余场景保持段落
  const first = lines[0].trim();
  if (lines.length > 1 && /(?:\.xt\b|[—–]\s*\S|\s-\s\S)/.test(first) && !SECTION_LABEL_RE.test(first)) {
    out.push(`### ${first}`);
    start = 1;
  }

  for (let i = start; i < lines.length; i++) {
    const line = lines[i];
    const trimmed = line.trim();

    // 注释里自带的围栏代码:原样保留围栏内容(不再二次处理)
    if (/^```/.test(trimmed)) {
      flush();
      const fenceLines = [trimmed];
      i++;
      while (i < lines.length) {
        fenceLines.push(lines[i].replace(/^\s+/, ''));
        if (/^```/.test(lines[i].trim())) {
          i++;
          break;
        }
        i++;
      }
      out.push(fenceLines.join('\n'));
      i--;
      continue;
    }

    if (trimmed === '') {
      if (mode === 'code') {
        // 代码块内空行:仅当后续仍是代码行时保留,否则结束代码块
        let k = i + 1;
        while (k < lines.length && lines[k].trim() === '') k++;
        if (k < lines.length && isCodeLine(lines[k], section, 'code')) {
          code.push('');
          continue;
        }
        flushCode();
        mode = '';
      } else {
        flush();
        mode = '';
      }
      continue;
    }

    const heading = /^#{1,6}\s+(.+)$/.exec(trimmed);
    if (heading) {
      flush();
      out.push(`#### ${heading[1].trim()}`);
      section = heading[1].trim();
      mode = '';
      continue;
    }
    const decor = DECOR_HEADING_RE.exec(trimmed);
    if (decor) {
      flush();
      out.push(`#### ${decor[1].trim()}`);
      section = decor[1].trim();
      mode = '';
      continue;
    }
    const labelOnly = SECTION_LABEL_RE.exec(trimmed);
    if (labelOnly) {
      flush();
      out.push(`#### ${labelOnly[1].trim()}`);
      section = labelOnly[1].trim();
      mode = '';
      continue;
    }
    const boldField = BOLD_FIELD_RE.exec(trimmed);
    if (boldField) {
      flush();
      out.push(`**${boldField[1]}**：${boldField[2].trim()}`);
      mode = '';
      continue;
    }
    const param = PARAM_RE.exec(trimmed);
    if (param) {
      flushPara();
      flushCode();
      bullets.push(`- **参数** ${param[1].trim()}：${param[2].trim()}`.replace(/：$/, ''));
      mode = 'bullets';
      continue;
    }
    const bullet = LIST_RE.exec(line);
    if (bullet) {
      flushPara();
      flushCode();
      bullets.push(`- ${bullet[1].trim()}`);
      mode = 'bullets';
      continue;
    }
    if (ORDERED_RE.test(line)) {
      flushPara();
      flushCode();
      bullets.push(trimmed);
      mode = 'bullets';
      continue;
    }

    if (isCodeLine(line, section, mode)) {
      flushPara();
      flushBullets();
      code.push(line.replace(/\s+$/, ''));
      mode = 'code';
      continue;
    }

    flushBullets();
    flushCode();
    para.push(trimmed);
    mode = 'para';
  }
  flush();
  return out.join('\n\n');
}

function looksLikeMarkdown(s: string): boolean {
  if (/```/.test(s)) return true;
  if (/^#{1,6}\s/m.test(s)) return true;
  if (/^\s*[-*+•]\s+/m.test(s)) return true;
  if (/^\s*\d+[.)、]\s+/m.test(s)) return true;
  if (/\*\*[^*\n]+\*\*/.test(s)) return true;
  if (/`[^`\n]+`/.test(s)) return true;
  if (/!?\[[^\]\n]+\]\([^)\n]+\)/.test(s)) return true;
  if (/^\s*>\s/m.test(s)) return true;
  if (/^\|.*\|/m.test(s)) return true;
  return false;
}

function escapePlain(s: string): string {
  return s
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/\\/g, '\\\\')
    .replace(/([`*_[\]|])/g, '\\$1');
}

/**
 * 自动识别悬浮内容格式并归一化为适合 Monaco Markdown 渲染的文本。
 * 不信任上游 kind:注释文档与纯文本都按实际内容判断;代码围栏内保持原样。
 */
export function formatHoverContent(raw: string, kind?: string): HoverFormatResult {
  const normalized = String(raw ?? '').replace(/\r\n?/g, '\n');
  if (!normalized.trim()) return { value: '', detected: 'plaintext' };

  const lines = normalized.split('\n');
  const out: string[] = [];
  let commentBlocks = 0;
  let i = 0;
  while (i < lines.length) {
    const line = lines[i];
    const fence = FENCE_RE.exec(line);
    if (fence) {
      // 围栏代码块原样复制(含内部 // 注释),不参与注释识别
      const marker = fence[1][0];
      const closeRe = marker === '`' ? /^\s*`{3,}\s*$/ : /^\s*~{3,}\s*$/;
      out.push(line);
      i++;
      while (i < lines.length) {
        out.push(lines[i]);
        if (closeRe.test(lines[i])) {
          i++;
          break;
        }
        i++;
      }
      continue;
    }
    if (COMMENT_RE.test(line)) {
      const block: string[] = [];
      let j = i;
      while (j < lines.length) {
        if (COMMENT_RE.test(lines[j])) {
          block.push(stripCommentLine(lines[j]));
          j++;
          continue;
        }
        if (lines[j].trim() === '') {
          let k = j;
          while (k < lines.length && lines[k].trim() === '') k++;
          if (k < lines.length && COMMENT_RE.test(lines[k])) {
            while (j < k) {
              block.push('');
              j++;
            }
            continue;
          }
        }
        break;
      }
      const md = commentBlockToMarkdown(block);
      if (md.trim()) {
        if (out.length > 0 && out[out.length - 1].trim() !== '') out.push('');
        out.push(md);
        if (j < lines.length && lines[j].trim() !== '') out.push('');
        commentBlocks++;
      }
      i = j;
      continue;
    }
    out.push(line);
    i++;
  }

  const combined = out.join('\n').replace(/[ \t]+\n/g, '\n').replace(/\n{3,}/g, '\n\n').trim();
  if (commentBlocks > 0) return { value: combined, detected: 'comment-doc' };
  if (looksLikeMarkdown(combined)) return { value: combined, detected: 'markdown' };

  // 纯文本:保留换行、转义 Markdown 控制符;kind 仅作为提示,不覆盖内容自动识别
  void kind;
  const plain = trimBlank(lines)
    .map((l) => escapePlain(l.replace(/\s+$/, '')))
    .join('  \n');
  return { value: plain, detected: 'plaintext' };
}
