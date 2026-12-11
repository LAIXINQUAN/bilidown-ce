# 回归校验

一条命令跑完所有验证，结果自动归档。

```
tools\verify\run-all.bat              # 全跑（含重新构建）
tools\verify\run-all.bat --no-build   # 跳过构建，只验手头这版
tools\verify\run-all.bat --quiet      # 只打印最后几行
```

## 为什么要固定成一条命令

这四项库替换（json / qr / md5 / http）和自写 remux 各有独立的验证手段，
分散在四次手敲命令里，很容易「只跑了主程序自测就以为都没事」。固定成一条
命令，每次改完才会真的全跑。

## 步骤与它实际在防什么

| 步骤 | 防的是什么 |
|---|---|
| 构建 | 编译不过。顺带 strip，27MB → 7.2MB |
| 主程序自测 | `bilidown.exe --selftest`，各核心里程碑的单元断言 |
| 二维码解码 | **用 OpenCV 这个第三个实现去读我们自己生成的 PNG**。qrcodegen 自己编自己解只能证明算法自洽，扫得出来才算数 |
| 编译 nettest / 网络层回归 | 真实 HTTP：范围请求、断点续传、取消、gzip、重定向、超时 |
| ffmpeg 挑选回归 | PATH 上躺着的同名假壳不能被当成可用 ffmpeg。三种现场（假壳独占 / 零字节 / 真货在场）分别验 |
| 编译 updatetest / 更新源解析 | **真的去读飞书那一页和 version.json**。防「公告页写着旧文案，程序里没人发现」，以及 notes 顶到 160 字节被截断 |
| 编译 remuxtest / remux 生成 / 结构 / 字节比对 | 自写 fmp4 remux。**逐样本 SHA-256 与源分片比对**，不是「时长看着对」 |

## 几个必须守住的点

**构建失败要算失败。** `build.bat` 在 exe 被占用时会以退出码 0 结束，把新产物
放到 `bilidown.new.exe` 旁边。那一刻若当成成功，后面所有步骤验的都是旧二进制
—— 全绿但毫无意义。脚本检测 `in use by a running window` 并强制判失败。

**remux 产物要先删。** 生成步骤失败时，上一次的 `remux-check.mp4` 还在，
后面的结构校验会对着它报绿，日志一路全过而这次 remux 根本没出东西。

**退化要和「同一对样本」的那次比。** remux 那几项的结果完全由输入分片决定。
换一对分片跑，绿红都说明不了代码 —— 所以基线按 samples 匹配往回找，找不到就
不做对比并在 note 里写明。否则「拿假分片做的故障注入实验」会被记成代码退化。

**读取输出要放线程里。** `for raw in proc.stdout` 会阻塞到子进程关掉管道，
直接在循环外等 `wait(timeout=)` 等于永远等不到超时。

**bat 必须 CRLF。** LF 换行的 .bat 在 cmd 里会把 `^` 续行吃掉，报
`'ot' / 'ho' is not recognized` 这种完全不指向根因的错。

## 产物

```
build/out/verify/<时间戳>/NN-<步骤>.log    本次每一步的原始输出
tools/verify/verify-history.json          机器可读历史（真源）
tools/verify/verify-log.md                给人看的视图，每次整份重渲染
```

`verify-log.md` 不要手改 —— 下次运行会按 JSON 整份重写。

## 样本

remux 校验需要一对真实 B 站分片（`X.m4s` + `X.audio.m4s`）。真实视频不入库，
按以下顺序找目录，找不到就整组 SKIP（缺样本不该让整套红掉，否则人会开始
习惯性忽略红）：

1. `$env:BD_SAMPLE_DIR`
2. `samples/`
3. `E:\lead-build\out`

## 单个脚本单独用

```bash
python tools/verify/mp4verify.py out.mp4                 # 容器结构
python tools/verify/sample_compare.py v.m4s a.m4s o.mp4  # 逐样本字节比对
python tools/verify/qr_cv_check.py qr.png                # OpenCV 解二维码
python tools/verify/build-remuxtest.py                   # 重编 remuxtest
python tools/verify/build-updatetest.bat                 # 重编 updatetest
tools\verify\updatetest.exe                              # 单独看更新源解析成什么样
```
