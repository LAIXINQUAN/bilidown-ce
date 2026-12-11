#!/usr/bin/env python3
"""全量回归：一条命令跑完所有验证，并把结果归档。

为什么要有这个脚本
    这四项能力（json/qr/md5/http）和自写 remux 各有独立验证手段，分散在
    四次手敲命令里。只跑主程序自测就以为没事，是很容易犯的错。固定成一条
    命令以后，每次改完都真的会全跑；再落一份历史，「哪次改动让哪条退化」
    才查得出来 —— 失败一闪而过、没有记录，等于没测。

用法
    python tools/verify/run-all.py             # 全跑（含重新构建）
    python tools/verify/run-all.py --no-build  # 跳过构建，只验证手头这版
    python tools/verify/run-all.py --quiet     # 只打印最后一行结论

产物
    build/out/verify/<时间戳>/NN-<步骤>.log   本次每一步的原始输出
    tools/verify/verify-history.json          机器可读历史（真源）
    tools/verify/verify-log.md                给人看的视图，随每次运行重渲染
"""

import json
import os
import subprocess
import sys
import threading
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
VERIFY = ROOT / 'tools' / 'verify'
OUT = ROOT / 'build' / 'out'
HISTORY = VERIFY / 'verify-history.json'
LOGMARK = VERIFY / 'verify-log.md'

# 历史里保留多少次运行。表格一行一次很便宜，但失败详情会带日志尾巴，
# 不封顶迟早把文件撑成没人看的东西。
KEEP_RUNS = 200
KEEP_FAILURE_DETAIL = 15
TAIL_LINES = 25

# --quiet 只影响回显，不影响归档：一次跑的记录必须完整，否则回头查
# 「那次为什么挂」就只剩一个结论没有现场。
QUIET = '--quiet' in sys.argv


# ---------------------------------------------------------------- 小工具

def decode(raw: bytes) -> str:
    """cmd.exe 出来的中文是 cp936，Python 自己写的是 UTF-8，两种都得接住。

    先按 UTF-8 试，失败再退 cp936。顺序不能反：GBK 解码对 UTF-8 字节流
    不会抛异常，只会吐一堆乱码，那样中文日志就全废了。
    """
    try:
        return raw.decode('utf-8')
    except UnicodeDecodeError:
        return raw.decode('gbk', 'replace')


def say(msg=''):
    """控制台是 cp936，输出里带 emoji/生僻字不能把整个脚本带崩。"""
    try:
        print(msg, flush=True)
    except UnicodeEncodeError:
        print(msg.encode('ascii', 'replace').decode('ascii'), flush=True)


def git_info():
    """当前代码状态。没提交时标 dirty：一个脏工作区上的绿勾不能当成保证。"""
    def run(args):
        try:
            return subprocess.run(args, cwd=ROOT, capture_output=True, text=True,
                                  timeout=10).stdout.strip()
        except Exception:
            return ''
    head = run(['git', 'rev-parse', '--short', 'HEAD']) or 'nogit'
    dirty = bool(run(['git', 'status', '--porcelain']))
    return head + ('+dirty' if dirty else '')


# ---------------------------------------------------------------- 跑一步

def run_step(name, cmd, env_extra=None, timeout=1800):
    """跑一个步骤，边跑边回显边存档，返回结果字典。

    用 Popen 流式读而不是 run(capture)：构建要几十秒，全程没有任何输出
    会让人以为卡死了。读取放线程里，是因为「for raw in stdout」会一直阻塞
    到子进程关掉管道 —— 直接在循环外等超时，等于永远等不到。
    """
    env = dict(os.environ)
    if env_extra:
        env.update(env_extra)

    started = datetime.now()
    lines = []

    proc = subprocess.Popen(
        cmd, cwd=str(ROOT), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        env=env, shell=isinstance(cmd, str))

    def drain():
        for raw in proc.stdout:
            text = decode(raw)
            lines.append(text)
            if not QUIET:
                say(text.rstrip('\n'))

    reader = threading.Thread(target=drain, daemon=True)
    reader.start()

    try:
        code = proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
        lines.append(f'\n[超时] 超过 {timeout}s，已终止\n')
        code = -9

    reader.join(timeout=5)
    elapsed = (datetime.now() - started).total_seconds()
    return {'name': name, 'code': code, 'dur': round(elapsed, 1), 'text': ''.join(lines)}


def tail(text, n=TAIL_LINES):
    rows = [r for r in text.splitlines() if r.strip()]
    return '\n'.join(rows[-n:])


# ---------------------------------------------------------------- 步骤表

def find_samples():
    """找一对真实的 B 站分片做 remux 校验。

    样本是真实视频，不入库，所以这里按候选目录找，找不到就整组跳过 ——
    不能因为缺样本就让整套回归红掉，那会逼人开始忽略红。
    """
    cands = []
    if os.environ.get('BD_SAMPLE_DIR'):
        cands.append(Path(os.environ['BD_SAMPLE_DIR']))
    cands += [ROOT / 'samples', Path(r'E:\lead-build\out')]

    for d in cands:
        if not d.is_dir():
            continue
        videos = sorted(p for p in d.glob('*.m4s') if not p.name.endswith('.audio.m4s'))
        for v in videos:
            a = v.with_name(v.stem + '.audio.m4s')
            return v, (a if a.exists() else None)
    return None, None


def build_steps(no_build):
    """返回 (步骤表, 用到的分片路径)。分片单独返回是给归档用的。"""
    steps = []
    samples = []

    if not no_build:
        steps.append(('构建', ['cmd', '/c', 'build.bat']))

    # 自测顺便把二维码导出来，省一次重复运行；导出失败会被自测里的
    # 「qr save png」那条抓住。
    qr_png = OUT / 'qr-check.png'
    steps.append(('主程序自测',
                  [str(OUT / 'bilidown.exe'), '--selftest'],
                  {'BD_QR_PNG': str(qr_png)}))
    steps.append(('二维码解码',
                  [sys.executable, str(VERIFY / 'qr_cv_check.py'), str(qr_png)]))

    steps.append(('编译 nettest', ['cmd', '/c', str(VERIFY / 'build-nettest.bat')]))
    steps.append(('网络层回归', [str(VERIFY / 'nettest.exe')]))

    # ffmpeg 挑选逻辑：PATH 上躺着的同名壳不能被当成可用 ffmpeg。
    # 这条是给「混流报 ffmpeg not found 或者干脆用错程序」那类问题上的锁，
    # 现场由 locate_regression.py 自己造（假壳 / 零字节 / 真货三种）。
    steps.append(('ffmpeg 挑选回归',
                  [sys.executable, str(VERIFY / 'locate_regression.py')]))

    # 更新源解析：真的去读飞书那一页和 version.json，把解析结果打出来。
    # 这条是给「公告页上写着旧文案、程序里没人发现」上的锁 —— bd-notes
    # 曾经停在 1.0.3 整整两个版本，就是因为没有任何东西真的去读过它。
    # 需要联网；断网时它会 fail，与 nettest 同性质。
    steps.append(('编译 updatetest',
                  ['cmd', '/c', str(VERIFY / 'build-updatetest.bat')]))
    steps.append(('更新源解析', [str(VERIFY / 'updatetest.exe')]))

    v, a = find_samples()
    if v and a:
        samples = [v, a]
        out_mp4 = OUT / 'remux-check.mp4'
        # 先删旧产物：生成失败时如果那个文件还在，后面的结构校验会对着
        # 上一次的 mp4 报绿 —— 明明这次 remux 根本没跑出东西，日志却全过。
        if out_mp4.exists():
            out_mp4.unlink()
        # 每次都重编，不判断 exe 是否存在：remux 源码改过而 exe 是旧的，
        # 后面三步会一路绿灯地验一段早就不存在的代码。
        steps.append(('编译 remuxtest',
                      [sys.executable, str(VERIFY / 'build-remuxtest.py')]))
        steps.append(('remux 生成',
                      [str(VERIFY / 'remuxtest.exe'), str(v), str(a), str(out_mp4)]))
        steps.append(('remux 结构',
                      [sys.executable, str(VERIFY / 'mp4verify.py'), str(out_mp4)]))
        steps.append(('remux 字节比对',
                      [sys.executable, str(VERIFY / 'sample_compare.py'),
                       str(v), str(a), str(out_mp4)]))
        # 取消语义：混流跑到一半点叉，必须立刻停手并报 canceled。
        # 这条用例是给「叉号点了下载不停」那个 bug 上的锁。
        cancel_mp4 = OUT / 'remux-cancel.mp4'
        if cancel_mp4.exists():
            cancel_mp4.unlink()
        steps.append(('remux 取消',
                      [str(VERIFY / 'remuxtest.exe'), str(v), str(a),
                       str(cancel_mp4), '--cancel', '30']))

        # ffmpeg 两条路径。remux 是 m4s 直拼（容器缝合），完全不碰 ffmpeg；
        # 而用户真正「混流」和「只取音轨」走的是 runFFmpegMerge / runFFmpegToMp3。
        # 1.0.3 的精简包缺 pipe 协议，runFFmpegMerge 因 -progress pipe:1 解析
        # 失败直接退出，混流全军覆没——套件里一条用例都没碰过它，所以漏了。
        # 用随包的精简包测，因为那才是用户手上的那份。
        bundled_ff = ROOT / 'build' / 'portable' / 'bin' / 'ffmpeg.exe'
        if bundled_ff.exists():
            merge_mp4 = OUT / 'merge-check.mp4'
            if merge_mp4.exists():
                merge_mp4.unlink()
            steps.append(('编译 mergetest',
                          [sys.executable, str(VERIFY / 'build-mergetest.py')]))
            steps.append(('混流（精简包）',
                          [str(OUT / 'mergetest.exe'), str(v), str(a),
                           str(merge_mp4), str(bundled_ff)]))
            mp3_out = OUT / 'mp3-check.mp3'
            if mp3_out.exists():
                mp3_out.unlink()
            steps.append(('编译 mp3test',
                          [sys.executable, str(VERIFY / 'build-mp3test.py')]))
            steps.append(('转 mp3（精简包）',
                          [str(OUT / 'mp3test.exe'), str(merge_mp4),
                           str(mp3_out), str(bundled_ff)]))
        else:
            steps.append(('ffmpeg 路径', ['cmd', '/c',
                          'echo [SKIP] 没有 build\\portable\\bin\\ffmpeg.exe']))
    else:
        steps.append(('remux 校验', ['cmd', '/c', 'echo [SKIP] 找不到样本分片']))

    return steps, samples


# ---------------------------------------------------------------- 归档

def load_history():
    if not HISTORY.exists():
        return []
    try:
        return json.loads(HISTORY.read_text(encoding='utf-8'))
    except Exception:
        # 历史坏了不能拖累当次回归：留个备份继续跑。
        HISTORY.rename(HISTORY.with_suffix('.json.bak'))
        return []


def render_markdown(history):
    """把历史渲染成人看的视图。

    JSON 是真源、这里是视图片：反过来解析 markdown 迟早被格式变化咬。
    """
    lines = [
        '# 回归记录',
        '',
        '由 `tools/verify/run-all.bat` 自动追加，**不要手改**（下次运行会整份重渲染）。',
        '机器可读的真源在 `verify-history.json`，本文件只是视图。',
        '',
        '| 时间 | 提交 | 结果 | 耗时 | 说明 |',
        '|---|---|---|---|---|',
    ]

    for run in history:
        ok, total = run['passed'], run['total']
        mark = '✅' if ok == total else '❌'
        notes = []

        if run.get('regressed'):
            notes.append('🔻 新退化：' + '、'.join(run['regressed']))
        if run.get('fixed'):
            notes.append('🔺 已修好：' + '、'.join(run['fixed']))
        failed = [s['name'] for s in run['steps'] if s['code'] != 0]
        if failed:
            notes.append('失败：' + '、'.join(failed))
        if run.get('note'):
            notes.insert(0, run['note'])

        lines.append('| {} | `{}` | {} {}/{} | {}s | {} |'.format(
            run['ts'], run['commit'], mark, ok, total, run['dur'],
            ' · '.join(notes).replace('|', '\\|') or '—'))

    details = [r for r in history if r.get('failures')][-KEEP_FAILURE_DETAIL:]
    if details:
        lines += ['', '## 失败详情', '']
        for run in details:
            lines.append(f'### {run["ts"]} · `{run["commit"]}`')
            lines.append('')
            for f in run['failures']:
                lines.append(f'**{f["name"]}**（exit {f["code"]}，原始日志 `{f["log"]}`）')
                lines.append('')
                lines.append('```')
                lines.append(f['tail'])
                lines.append('```')
                lines.append('')

    return '\n'.join(lines) + '\n'


def main():
    no_build = '--no-build' in sys.argv
    quiet = QUIET

    stamp = datetime.now().strftime('%Y%m%d-%H%M%S')
    logdir = OUT / 'verify' / stamp
    logdir.mkdir(parents=True, exist_ok=True)

    history = load_history()

    if not quiet:
        say(f'=== 回归 {stamp} ===')
        say(f'    {ROOT}')

    steps = []
    note = ''
    plan, sample_files = build_steps(no_build)
    for idx, item in enumerate(plan):
        name, cmd = item[0], item[1]
        extra = item[2] if len(item) > 2 else None
        if not quiet:
            say('')
            say(f'--- {name} ---')
        res = run_step(name, cmd, extra)
        logfile = logdir / f'{idx:02d}-{name}.log'
        logfile.write_text(res['text'], encoding='utf-8')

        # 构建脚本在 exe 被占用时会以退出码 0 结束并把新产物放旁边。
        # 那一刻若当成成功，后面所有步骤验的都是旧二进制 —— 假绿。
        if name == '构建' and 'in use by a running window' in res['text']:
            res['code'] = 1
            res['text'] += '\n[判定失败] exe 被占用，新构建没装上去，后续步骤会验到旧二进制\n'
            note = '构建未生效（exe 占用）'

        steps.append({
            'name': name, 'code': res['code'], 'dur': res['dur'],
            'log': str(logfile.relative_to(ROOT)),
        })

        if res['code'] != 0 and not quiet:
            say(f'[FAIL] {name}  exit={res["code"]}')

    passed = sum(1 for s in steps if s['code'] == 0)
    total = len(steps)

    # 退化判定要和「同一对样本」的那次比，不是和「上一次」比。
    # remux 那几项的结果完全由样本决定：换一对分片跑，绿红都说明不了代码。
    # 所以往回找最近一次样本相同的记录；找不到就不做对比（note 里写明），
    # 免得把测试输入的变化当成代码退化。
    mine = [str(p) for p in sample_files]
    base = next((r for r in reversed(history) if r.get('samples', []) == mine), None)
    base_state = {s['name']: s['code'] == 0 for s in base['steps']} if base else {}
    if history and base is not history[-1]:
        note = (note + '；' if note else '') + '对比基准非最近一次（样本不同）'

    regressed = [s['name'] for s in steps
                 if s['code'] != 0 and base_state.get(s['name']) is True]
    fixed = [s['name'] for s in steps
             if s['code'] == 0 and base_state.get(s['name']) is False]

    failures = []
    for s in steps:
        if s['code'] == 0:
            continue
        raw = (ROOT / s['log']).read_text(encoding='utf-8', errors='replace')
        failures.append({'name': s['name'], 'code': s['code'],
                         'log': s['log'], 'tail': tail(raw)})

    run = {
        'ts': datetime.now().strftime('%Y-%m-%d %H:%M:%S'),
        'commit': git_info(),
        'passed': passed, 'total': total,
        'dur': round(sum(s['dur'] for s in steps), 1),
        'steps': steps, 'regressed': regressed, 'fixed': fixed,
        'failures': failures, 'note': note,
        # 记下这一趟用的是哪对分片。remux 那几项的结果完全取决于样本，
        # 不记就等于把「样本是坏的」和「代码是坏的」写成同一行。
        'samples': [str(p) for p in sample_files],
    }
    history.append(run)
    history = history[-KEEP_RUNS:]

    HISTORY.write_text(json.dumps(history, ensure_ascii=False, indent=2), encoding='utf-8')
    LOGMARK.write_text(render_markdown(history), encoding='utf-8')

    say('')
    if passed == total:
        say(f'=== ALL PASSED ({total} 项, {run["dur"]}s) ===')
    else:
        say(f'=== {total - passed} 项失败 ({passed}/{total}, {run["dur"]}s) ===')
        for f in failures:
            say(f'    ✗ {f["name"]}')
        say(f'    详情：{LOGMARK.relative_to(ROOT)}')
        if regressed:
            say(f'    🔻 新退化：{"、".join(regressed)}')
    if fixed:
        say(f'    🔺 已修好：{"、".join(fixed)}')

    return 0 if passed == total else 1


if __name__ == '__main__':
    sys.exit(main())
