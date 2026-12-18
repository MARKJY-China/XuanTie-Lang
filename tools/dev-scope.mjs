#!/usr/bin/env node
// tools/dev-scope.mjs —— dev 滚动构建的「编译器/运行时」范围唯一真源。
//
// 被两处共用:
//   1) .github/workflows/dev.yml 的门禁:仅当改动含编译器或运行时路径才重发 dev;
//   2) tools/dev-release-notes.mjs:新增/修复/性能只收编译器/运行时提交,
//      其余提交统一放末尾「其他改动」。
//
// 用法(CLI):
//   node tools/dev-scope.mjs --check-file <路径列表文件>
//     文件中任一行为编译器/运行时路径则退出 0,否则退出 1;
//     命中项逐行打印,便于 Actions 日志核对。
//   node tools/dev-scope.mjs --path <路径> [--path ...]
//     单路径判定;退出码同上。
//   node tools/dev-scope.mjs --explain
//     打印当前规则。
import { existsSync, readFileSync } from 'node:fs'
import { resolve } from 'node:path'
import { pathToFileURL } from 'node:url'

// 路径均以仓库根为基准、正斜杠分隔。
// 编译器 = XTC 自举源码(xuantie_compiler/) + GSC/解释器 Go 源
// (main.go、lexer/parser/ast/compiler/evaluator/stdlib/object/token、go.mod/sum)。
// 运行时 = runtime/。
export const COMPILER_RUNTIME_PATTERNS = [
  /^xuantie_compiler\//,
  /^runtime\//,
  /^main\.go$/,
  /^compiler\//,
  /^evaluator\//,
  /^stdlib\//,
  /^lexer\//,
  /^parser\//,
  /^ast\//,
  /^object\//,
  /^token\//,
  /^go\.mod$/,
  /^go\.sum$/,
]

export const COMPILER_RUNTIME_RULE =
  '编译器: xuantie_compiler/、main.go、compiler/、evaluator/、stdlib/、lexer/、parser/、ast/、object/、token/、go.mod、go.sum；运行时: runtime/'

export function normalizeRepoPath(p) {
  return String(p || '')
    .trim()
    .replace(/\\/g, '/')
    .replace(/^\.\//, '')
}

export function isCompilerRuntimePath(p) {
  const path = normalizeRepoPath(p)
  if (!path) return false
  return COMPILER_RUNTIME_PATTERNS.some((re) => re.test(path))
}

function readPathsFromFile(file) {
  if (!existsSync(file)) {
    console.error(`[dev-scope] 找不到路径列表: ${file}`)
    process.exit(2)
  }
  return readFileSync(file, 'utf8')
    .split(/\r?\n/)
    .map(normalizeRepoPath)
    .filter(Boolean)
}

function cli() {
  const args = process.argv.slice(2)
  if (args.includes('--explain')) {
    console.log(COMPILER_RUNTIME_RULE)
    process.exit(0)
  }
  let paths = []
  for (let i = 0; i < args.length; i++) {
    if (args[i] === '--check-file') {
      const file = args[++i]
      if (!file) {
        console.error('[dev-scope] --check-file 需要文件路径')
        process.exit(2)
      }
      paths = paths.concat(readPathsFromFile(file))
    } else if (args[i] === '--path') {
      const p = args[++i]
      if (!p) {
        console.error('[dev-scope] --path 需要路径')
        process.exit(2)
      }
      paths.push(normalizeRepoPath(p))
    }
  }
  if (paths.length === 0) {
    console.error('[dev-scope] 未提供 --check-file 或 --path')
    process.exit(2)
  }
  const matched = [...new Set(paths.filter(isCompilerRuntimePath))]
  if (matched.length > 0) {
    for (const p of matched) console.log(`[编译器/运行时] ${p}`)
    process.exit(0)
  }
  console.log('[dev-scope] 未命中编译器/运行时路径')
  process.exit(1)
}

const isMain =
  process.argv[1] && import.meta.url === pathToFileURL(resolve(process.argv[1])).href
if (isMain) cli()
