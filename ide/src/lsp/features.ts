// 把 xt_lsp 的能力挂到 Monaco:补全(拼音过滤)/悬停/大纲/诊断/Ctrl+点击与 F12 跳定义
// 服务器能力边界:无 references/rename/formatting/signatureHelp(lsp/xt_lsp.xt 能力声明),
// definition 跳转因此走自定义命令而非 Monaco 内置 provider —— 内置跳转要求目标模型已存在。
import * as monaco from 'monaco-editor';
import { XT_LANGUAGE_ID } from '../lang/xt';
import type { XtLspClient } from './client';
import { withPinyinFilter } from '../pinyin';
import { pathToUri, uriToPath } from '../uri';
import * as backend from '../backend';
import { dirname } from '../util';
import { METHOD_DOCS } from '../docs/api-docs.generated';
import { mergeAllowAnnotation } from './warning-ignore';
import { formatHoverContent } from './hover-format';
import type { CompletionItemDto, DiagnosticDto, HoverDto, LocationDto, SymbolInfoDto } from '../types';

export interface FeatureHooks {
  openAt(path: string, line: number, column: number): void;
  onDiagnostics(path: string, diags: DiagnosticDto[]): void;
  /** 内置方法 Ctrl+点击/跳定义兜底:打开 API 文档书方法页 */
  openMethodDocs?(name: string): void;
  /** 把警告码加入项目 玄铁.配置.toml 的 忽略警告 */
  ignoreWarningProject?(code: string): void;
}

function mapCompletionKind(k: number | undefined): monaco.languages.CompletionItemKind {
  switch (k) {
    case 3:
      return monaco.languages.CompletionItemKind.Function;
    case 7:
      return monaco.languages.CompletionItemKind.Class;
    case 6:
      return monaco.languages.CompletionItemKind.Variable;
    case 14:
      return monaco.languages.CompletionItemKind.Keyword;
    case 2:
      return monaco.languages.CompletionItemKind.Method;
    case 9:
      return monaco.languages.CompletionItemKind.Module;
    case 22:
      return monaco.languages.CompletionItemKind.Struct;
    default:
      return monaco.languages.CompletionItemKind.Text;
  }
}

function mapSeverity(s: number): monaco.MarkerSeverity {
  if (s === 1) return monaco.MarkerSeverity.Error;
  if (s === 3) return monaco.MarkerSeverity.Info;
  if (s === 4) return monaco.MarkerSeverity.Hint;
  return monaco.MarkerSeverity.Warning;
}

function modelPath(model: monaco.editor.ITextModel): string {
  return uriToPath(model.uri.toString());
}

/** 光标处的成员方法名(`源.取字节` 的 取字节),用于内置方法悬停/跳文档。 */
function methodAtPosition(
  model: monaco.editor.ITextModel,
  position: monaco.Position,
): { name: string; range: monaco.Range } | null {
  const word = model.getWordAtPosition(position);
  if (!word) return null;
  const line = model.getLineContent(position.lineNumber);
  const before = line.slice(0, word.startColumn - 1);
  if (!before.endsWith('.')) return null;
  let name = word.word;
  let endColumn = word.endColumn;
  const after = line.charAt(endColumn - 1);
  if (after === '?' || after === '？') {
    name += after;
    endColumn += 1;
  }
  return {
    name,
    range: new monaco.Range(position.lineNumber, word.startColumn, position.lineNumber, endColumn),
  };
}

/** 内置方法悬停内容:同一方法名可能有字符串/字节/数组多份实现,逐一列出。 */
function methodHoverMarkdown(name: string): string | null {
  const seen = new Set<string>();
  const blocks: string[] = [];
  for (const d of METHOD_DOCS) {
    if (d.name !== name) continue;
    const key = `${d.receiver}|${d.signature}`;
    if (seen.has(key)) continue;
    seen.add(key);
    blocks.push(`**${d.receiver}.${name}**\n\n\`${d.signature}\`\n\n${d.summary}`);
  }
  if (blocks.length === 0) return null;
  return blocks.join('\n\n---\n\n') + '\n\n_按住 Ctrl 点击方法名打开 API 文档书_';
}


// ---- 诊断悬浮:警告的「忽略警告 / 忽略并应用于整个项目」(替代 Monaco 快速修复) ----
const IGNORE_WARNING_LINE_CMD = 'xuantie.ignoreWarningLine';
const IGNORE_WARNING_PROJECT_CMD = 'xuantie.ignoreWarningProject';

function commandLink(label: string, command: string, args: unknown[]): string {
  return `[${label}](command:${command}?${encodeURIComponent(JSON.stringify(args))})`;
}

/** 光标处命中的第一条带 [Wxxx] 的警告标记;用于悬浮里的忽略操作。 */
function warningAtPosition(
  model: monaco.editor.ITextModel,
  position: monaco.Position,
): {
  code: string;
  startLineNumber: number;
  startColumn: number;
  endLineNumber: number;
  endColumn: number;
} | null {
  const markers = monaco.editor.getModelMarkers({ resource: model.uri });
  for (const m of markers) {
    if (m.severity !== monaco.MarkerSeverity.Warning) continue;
    const hit = /\[(W\d{3})\]/.exec(m.message);
    if (!hit) continue;
    if (position.lineNumber < m.startLineNumber || position.lineNumber > m.endLineNumber) continue;
    if (position.lineNumber === m.startLineNumber && position.column < m.startColumn) continue;
    if (position.lineNumber === m.endLineNumber && position.column > m.endColumn) continue;
    return {
      code: hit[1],
      startLineNumber: m.startLineNumber,
      startColumn: m.startColumn,
      endLineNumber: m.endLineNumber,
      endColumn: m.endColumn,
    };
  }
  return null;
}

function applyIgnoreWarningEdit(model: monaco.editor.ITextModel, lineNumber: number, code: string): void {
  if (!Number.isFinite(lineNumber) || lineNumber < 1 || lineNumber > model.getLineCount()) return;
  const prevNo = lineNumber - 1;
  const prevText = prevNo >= 1 ? model.getLineContent(prevNo) : '';
  const merged = mergeAllowAnnotation(prevText, code);
  if (merged !== null) {
    if (merged === prevText) return;
    const edit = {
      range: new monaco.Range(prevNo, 1, prevNo, prevText.length + 1),
      text: merged,
    };
    const editor = monaco.editor.getEditors().find((ed) => ed.getModel() === model);
    if (editor) {
      editor.pushUndoStop();
      editor.executeEdits('ignore-warning', [edit]);
      editor.pushUndoStop();
    } else {
      model.applyEdits([edit]);
    }
    return;
  }
  const lineText = model.getLineContent(lineNumber);
  const indent = /^\s*/.exec(lineText)?.[0] ?? '';
  const edit = {
    range: new monaco.Range(lineNumber, 1, lineNumber, 1),
    text: `${indent}@允许(${code})\n`,
  };
  const editor = monaco.editor.getEditors().find((ed) => ed.getModel() === model);
  if (editor) {
    editor.pushUndoStop();
    editor.executeEdits('ignore-warning', [edit]);
    editor.pushUndoStop();
  } else {
    model.applyEdits([edit]);
  }
}

// ---- 引 "路径" 文件补全 ----
// 只在双引号字符串内、且该字符串是 引 的第一个实参时触发;LSP 未连接也可用。
// 目录一律插 "/"(玄铁相对路径规范,反斜杠会触发 W006)。
function isAbsoluteFsPath(p: string): boolean {
  return /^[a-zA-Z]:[\\/]/.test(p) || p.startsWith('\\') || p.startsWith('/');
}

function importPathContext(
  model: monaco.editor.ITextModel,
  position: monaco.Position,
): { dir: string; leaf: string; startColumn: number } | null {
  const before = model.getLineContent(position.lineNumber).slice(0, position.column - 1);
  // 引 前面不能是标识符字符，后面允许空白；捕获当前尚未闭合的路径前缀
  const m = /(?:^|[^\w\u4e00-\u9fff])引\s+"([^"]*)$/.exec(before);
  if (!m) return null;
  const partial = m[1];
  const sep = Math.max(partial.lastIndexOf('/'), partial.lastIndexOf('\\'));
  const dirPart = sep >= 0 ? partial.slice(0, sep + 1) : '';
  const leaf = partial.slice(sep + 1);
  const baseDir = dirname(modelPath(model));
  const dir = dirPart
    ? isAbsoluteFsPath(dirPart)
      ? dirPart
      : baseDir + (baseDir.includes('\\') ? '\\' : '/') + dirPart
    : baseDir;
  return { dir, leaf, startColumn: position.column - leaf.length };
}

const importDirCache = new Map<string, { at: number; names: string[] }>();
const IMPORT_DIR_CACHE_MS = 1500;

async function listImportDir(dir: string): Promise<string[]> {
  const key = dir.toLowerCase();
  const hit = importDirCache.get(key);
  if (hit && Date.now() - hit.at < IMPORT_DIR_CACHE_MS) return hit.names;
  try {
    const names = await backend.fsListDir(dir);
    importDirCache.set(key, { at: Date.now(), names });
    return names;
  } catch {
    return [];
  }
}

// 静态符号兜底:逐行提取顶层 函/型/口/设/常 声明(LSP 不可用或请求失败时,大纲仍然可用)
const SYM_LINE_RE =
  /^\s*(?:(?:公|私|护|覆)\s+)*(?:(异步)\s+)?(函|型|口|设|常)\s+([^\s({=:.]+)/;

function staticSymbols(model: monaco.editor.ITextModel): monaco.languages.DocumentSymbol[] {
  const out: monaco.languages.DocumentSymbol[] = [];
  const lines = model.getLinesContent();
  for (let i = 0; i < lines.length; i++) {
    const m = SYM_LINE_RE.exec(lines[i]);
    if (!m) continue;
    const kindMap: Record<string, monaco.languages.SymbolKind> = {
      函: monaco.languages.SymbolKind.Function,
      型: monaco.languages.SymbolKind.Class,
      口: monaco.languages.SymbolKind.Interface,
      设: monaco.languages.SymbolKind.Variable,
      常: monaco.languages.SymbolKind.Constant,
    };
    const line = i + 1;
    const col = lines[i].indexOf(m[3]) + 1;
    const range = new monaco.Range(line, col, line, col + m[3].length);
    out.push({
      name: m[3],
      detail: m[2] + (m[1] ? '(异步)' : ''),
      kind: kindMap[m[2]] ?? monaco.languages.SymbolKind.Variable,
      range,
      selectionRange: range,
      tags: [],
    });
  }
  return out;
}

export function attachLspFeatures(
  client: XtLspClient,
  editor: monaco.editor.IStandaloneCodeEditor,
  hooks: FeatureHooks,
): { dispose(): void } {
  const disposables: monaco.IDisposable[] = [];

  disposables.push(
    monaco.languages.registerCompletionItemProvider(XT_LANGUAGE_ID, {
      triggerCharacters: ['.', '@', '"'],
      async provideCompletionItems(model, position) {
        if (!client.connected) return { suggestions: [] };
        // 先冲刷防抖中的改动,保证 LSP 能看到刚输入的「.」(否则 数学. 退化成关键字补全)
        client.flushChange(modelPath(model));
        let result: unknown;
        try {
          result = await client.request('textDocument/completion', {
            textDocument: { uri: pathToUri(modelPath(model)) },
            position: { line: position.lineNumber - 1, character: position.column - 1 },
          });
        } catch (err) {
          console.error('[补全] LSP completion 失败:', err);
          return { suggestions: [] };
        }
        const items = (Array.isArray(result) ? result : []) as CompletionItemDto[];
        const word = model.getWordUntilPosition(position);
        const startColumn = word.startColumn > 0 ? word.startColumn : position.column;
        const range = new monaco.Range(
          position.lineNumber,
          startColumn,
          position.lineNumber,
          word.endColumn > 0 ? word.endColumn : position.column,
        );
        const suggestions = items.map(
          (it): monaco.languages.CompletionItem => ({
            label: it.label,
            kind: mapCompletionKind(it.kind),
            detail: it.detail,
            sortText: it.sortText,
            filterText: withPinyinFilter(it.label),
            insertText: it.insertText ?? it.label,
            insertTextRules:
              it.insertTextFormat === 2
                ? monaco.languages.CompletionItemInsertTextRule.InsertAsSnippet
                : undefined,
            range,
          }),
        );
        return { suggestions };
      },
    }),
  );

  // 引 "…" 文件路径补全:目录进目录、.xt 文件直接补全;与 LSP 补全并行存在。
  disposables.push(
    monaco.languages.registerCompletionItemProvider(XT_LANGUAGE_ID, {
      triggerCharacters: ['/', '\\', '"'],
      async provideCompletionItems(model, position, _context, token) {
        const ctx = importPathContext(model, position);
        if (!ctx) return { suggestions: [] };
        const entries = await listImportDir(ctx.dir);
        if (token.isCancellationRequested) return { suggestions: [] };
        const range = new monaco.Range(
          position.lineNumber,
          ctx.startColumn,
          position.lineNumber,
          position.column,
        );
        const suggestions: monaco.languages.CompletionItem[] = [
          {
            label: '../',
            kind: monaco.languages.CompletionItemKind.Folder,
            detail: '上一级目录',
            sortText: '00_..',
            filterText: '../',
            insertText: '../',
            range,
          },
        ];
        for (const raw of entries) {
          const isDir = raw.endsWith('/');
          const name = isDir ? raw.slice(0, -1) : raw;
          if (!name) continue;
          if (!isDir && !/\.xt$/i.test(name)) continue;
          const insertText = isDir ? name + '/' : name;
          suggestions.push({
            label: insertText,
            kind: isDir
              ? monaco.languages.CompletionItemKind.Folder
              : monaco.languages.CompletionItemKind.File,
            detail: isDir ? '目录' : '玄铁模块',
            sortText: (isDir ? '0_' : '1_') + name.toLowerCase(),
            filterText: insertText,
            insertText,
            range,
          });
        }
        return { suggestions };
      },
    }),
  );

  disposables.push(
    monaco.languages.registerHoverProvider(XT_LANGUAGE_ID, {
      async provideHover(model, position) {
        if (!client.connected) return null;
        let result: unknown;
        try {
          result = await client.request('textDocument/hover', {
            textDocument: { uri: pathToUri(modelPath(model)) },
            position: { line: position.lineNumber - 1, character: position.column - 1 },
          });
        } catch (err) {
          console.error('[悬停] LSP hover 失败:', err);
          return null;
        }
        const hover = result as HoverDto | null;
        if (!hover || !hover.contents || !hover.contents.value) return null;
        // Monaco 0.52 的 hover 提供者结果必须带 range(否则 getHover.isValid 会丢弃);
        // 之前这里返回 range: undefined,LSP 悬停实际会被过滤掉。用光标词范围兜底。
        const word = model.getWordAtPosition(position);
        const range = word
          ? new monaco.Range(position.lineNumber, word.startColumn, position.lineNumber, word.endColumn)
          : new monaco.Range(position.lineNumber, position.column, position.lineNumber, position.column + 1);
        // 自动识别悬浮内容格式:源码注释块 → Markdown 结构;已有 MD 原样;纯文本安全保留换行。
        const formatted = formatHoverContent(hover.contents.value, hover.contents.kind);
        return { range, contents: [{ value: formatted.value }] };
      },
    }),
  );

  // 警告悬浮:去掉 Monaco 快速修复入口,直接在悬浮内容里提供两个操作。
  // - 忽略警告:在当前语句前写入/合并 @允许(Wxxx)
  // - 忽略并应用于整个项目:写入/合并 玄铁.配置.toml 的 忽略警告
  // 命令链接由 Monaco 的 CommandOpener 执行,args 经 JSON+URL 编码。
  disposables.push(
    monaco.editor.registerCommand(
      IGNORE_WARNING_PROJECT_CMD,
      (_accessor: unknown, code: unknown) => {
        if (typeof code === 'string' && code) hooks.ignoreWarningProject?.(code);
      },
    ),
  );
  disposables.push(
    monaco.editor.registerCommand(
      IGNORE_WARNING_LINE_CMD,
      (_accessor: unknown, uriStr: unknown, lineNo: unknown, code: unknown) => {
        if (typeof uriStr !== 'string' || typeof code !== 'string' || !code) return;
        const lineNumber = typeof lineNo === 'number' ? lineNo : Number(lineNo);
        const model = monaco.editor.getModel(monaco.Uri.parse(uriStr));
        if (!model) return;
        applyIgnoreWarningEdit(model, lineNumber, code);
      },
    ),
  );
  disposables.push(
    monaco.languages.registerHoverProvider(XT_LANGUAGE_ID, {
      provideHover(model, position) {
        const warning = warningAtPosition(model, position);
        if (!warning) return null;
        const uri = model.uri.toString();
        const ignoreLine = commandLink('忽略警告', IGNORE_WARNING_LINE_CMD, [
          uri,
          warning.startLineNumber,
          warning.code,
        ]);
        const ignoreProject = commandLink('忽略并应用于整个项目', IGNORE_WARNING_PROJECT_CMD, [
          warning.code,
        ]);
        return {
          range: new monaco.Range(
            warning.startLineNumber,
            warning.startColumn,
            warning.endLineNumber,
            warning.endColumn,
          ),
          contents: [
            {
              value: `处理警告：${ignoreLine} ｜ ${ignoreProject}`,
              isTrusted: true,
            },
          ],
        };
      },
    }),
  );

  // 内置方法悬停:与 LSP hover 并行;LSP 不提供成员文档时这里兜住。
  disposables.push(
    monaco.languages.registerHoverProvider(XT_LANGUAGE_ID, {
      provideHover(model, position) {
        const hit = methodAtPosition(model, position);
        if (!hit) return null;
        const body = methodHoverMarkdown(hit.name);
        if (!body) return null;
        return { range: hit.range, contents: [{ value: formatHoverContent(body).value }] };
      },
    }),
  );

  disposables.push(
    monaco.languages.registerDocumentSymbolProvider(XT_LANGUAGE_ID, {
      async provideDocumentSymbols(model) {
        if (client.connected) {
          try {
            const result = await client.request('textDocument/documentSymbol', {
              textDocument: { uri: pathToUri(modelPath(model)) },
            });
            const syms = (Array.isArray(result) ? result : []) as SymbolInfoDto[];
            if (syms.length > 0) {
              return syms.map((s) => {
                const r = s.location.range;
                const range = new monaco.Range(
                  r.start.line + 1,
                  r.start.character + 1,
                  r.end.line + 1,
                  r.end.character + 1,
                );
                // LSP SymbolKind 1 起,monaco.languages.SymbolKind 0 起,数值差 1
                return {
                  name: s.name,
                  detail: '',
                  kind: (s.kind - 1) as monaco.languages.SymbolKind,
                  range,
                  selectionRange: range,
                  tags: [],
                };
              });
            }
          } catch (err) {
            // 报错优于静默:留下线索(Ctrl+Shift+I 可见),同时走静态兜底
            console.error('[符号] LSP documentSymbol 失败,走静态兜底:', err);
          }
        }
        return staticSymbols(model);
      },
    }),
  );

  client.onDiagnostics((path, diags) => {
    const model = monaco.editor.getModel(monaco.Uri.file(path));
    if (model) {
      monaco.editor.setModelMarkers(
        model,
        'xt_lsp',
        diags.map((d) => ({
          startLineNumber: d.range.start.line + 1,
          startColumn: d.range.start.character + 1,
          endLineNumber: d.range.end.line + 1,
          endColumn: Math.max(d.range.end.character + 2, d.range.start.character + 2),
          message: d.message,
          severity: mapSeverity(d.severity),
          source: d.source ?? 'xtc',
        })),
      );
    }
    hooks.onDiagnostics(path, diags);
  });

  async function goToDefinition(posOverride?: monaco.Position): Promise<void> {
    const model = editor.getModel();
    const pos = posOverride ?? editor.getPosition();
    if (!model || !pos) return;
    const methodHit = methodAtPosition(model, pos);
    const openDocs = (): void => {
      if (methodHit) hooks.openMethodDocs?.(methodHit.name);
    };
    // LSP 断线时仍允许内置方法跳文档
    if (!client.connected) {
      openDocs();
      return;
    }
    let result: unknown;
    try {
      result = await client.request('textDocument/definition', {
        textDocument: { uri: pathToUri(modelPath(model)) },
        position: { line: pos.lineNumber - 1, character: pos.column - 1 },
      });
    } catch {
      openDocs();
      return;
    }
    const loc = result as LocationDto | null;
    if (!loc || !loc.range) {
      openDocs();
      return;
    }
    hooks.openAt(uriToPath(loc.uri), loc.range.start.line + 1, loc.range.start.character + 1);
  }

  // addCommand 返回命令 id(string|null)而非 IDisposable,不进 disposables
  editor.addCommand(monaco.KeyMod.CtrlCmd | monaco.KeyCode.F12, () => void goToDefinition());
  disposables.push(
    editor.onMouseDown((e) => {
      if (e.event.leftButton && (e.event.ctrlKey || e.event.metaKey) && e.target.position) {
        void goToDefinition(e.target.position);
      }
    }),
  );

  return {
    dispose: () => {
      disposables.forEach((d) => d.dispose());
    },
  };
}
