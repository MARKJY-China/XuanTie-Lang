// 一键运行:优先 `xtc pao <文件.xt>`(编译+运行一步式,go run 语义);
// 旧版 xtc 不认 pao(实测:截至 2026-09-30 所有已构建二进制都只认 tie),
// 回退两步:tie 产物到应用缓存目录 → 运行产物(PowerShell 单命令串起来)。
import * as backend from '../backend';
import { resolveXtc } from '../settings';
import { basename, dirname } from '../util';
import type { TerminalPane } from '../term/terminal';

function psQuote(s: string): string {
  return `'${s.replace(/'/g, "''")}'`;
}

export class Runner {
  constructor(
    private term: TerminalPane,
    private getWorkspace: () => string,
  ) {}

  /** 直接启动文件树里的可执行程序/脚本:独立命令行窗口,不占 IDE 输出面板。 */
  async runExecutable(path: string): Promise<void> {
    const cwd = this.getWorkspace() || dirname(path);
    const lower = path.toLowerCase();
    const win = navigator.userAgent.includes('Windows');
    if (lower.endsWith('.exe')) {
      if (!win) throw new Error('当前平台不能直接运行 .exe 文件');
      await backend.spawnExternal(path, [], cwd);
      return;
    }
    if (lower.endsWith('.bat') || lower.endsWith('.cmd')) {
      if (!win) throw new Error('当前平台不能直接运行 .bat/.cmd 文件');
      await backend.spawnExternal('cmd.exe', ['/d', '/c', path], cwd);
      return;
    }
    if (lower.endsWith('.ps1')) {
      await backend.spawnExternal('powershell.exe',
        ['-NoLogo', '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', path], cwd);
      return;
    }
    if (lower.endsWith('.sh')) {
      await backend.spawnExternal(win ? 'bash.exe' : 'bash', [path], cwd);
      return;
    }
    throw new Error('该文件不是可执行程序');
  }


  async runFile(path: string, args: string[] = []): Promise<void> {
    const xtc = await resolveXtc();
    if (!xtc) {
      throw new Error('未找到 xtc:请在设置里配置 xtc.exe 路径,或把它加入 PATH');
    }
    const cwd = this.getWorkspace() || dirname(path);
    const pao = await backend.toolPaoSupport(xtc).catch(() => false);
    if (pao) {
      const paoArgs = ['pao', path];
      if (args.length > 0) paoArgs.push('--', ...args);
      await this.term.runCommand(`运行 · ${basename(path)}`, cwd, xtc, paoArgs, undefined, 'output');
      return;
    }
    const cache = await backend.runCacheDir();
    const out = backend.joinPath(cache, `foundry_${Date.now()}.exe`);
    const runArgs = args.map((a) => ' ' + psQuote(a)).join('');
    const cmd =
      `& ${psQuote(xtc)} tie ${psQuote(path)} -sc ${psQuote(out)}` +
      `; if ($LASTEXITCODE -eq 0) { & ${psQuote(out)}${runArgs} }`;
    await this.term.runCommand(
      `运行 · ${basename(path)}(tie+运行)`,
      cwd,
      'powershell.exe',
      ['-NoLogo', '-Command', cmd],
      undefined,
      'output',
    );
  }
}
