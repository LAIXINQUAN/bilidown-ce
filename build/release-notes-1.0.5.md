## 修掉「明明装了 ffmpeg，程序却说找不到」这一类问题

程序启动时要挑一个 ffmpeg 用。原来挑法是：按顺序看几个候选路径，**第一个存在的文件就当可用**，选中就结束。

问题是「存在」不等于「能用」。PATH 上完全可能躺着一个名字叫 `ffmpeg.exe`、被调用时退出码还是 0、但根本不是 ffmpeg 的东西——有些 Python 发行版的 `Scripts\` 目录里就塞着这种包装器。选中它之后，混流和转 mp3 会以一个完全看不懂的报错收场，而去设置页手动填路径因为优先级更高，反倒能用，于是现象就成了「有时行有时不行」。

现在每个候选都要真跑一次 `ffmpeg -version`：退出码非 0，或者输出里根本没有 `ffmpeg version` 这一行，就跳过，接着试下一个。全部跳过时日志里写一行「候选 N 个，全部跳过」。

顺带把挑选过程写进日志了，以前这里一句话都不记：

```
[ffmpeg] 使用 C:\...\bin\ffmpeg.exe（ffmpeg version 7.1 Copyright (c) 2000-2024 the FFmpeg developers）
[ffmpeg] 跳过 D:\Python\Scripts\ffmpeg.exe（不是可用的 ffmpeg，rc=0）
```

以后遇到「混流失败」，先看日志里它到底挑的是谁，不用再猜。

## 关于判断标准的一次纠正

最初的修法是「能跑通 `-version` 就算数」。但机器上有个 2013 年的老 ffmpeg（`N-55702-g920046a`，gcc 4.7.3 编的），它跑 `-version` 完全正常，也不认 `-hide_banner`——可它**真的能干活**，remux 和转 mp3 实测都成功。按「跑得通就算数」会把它判成假货，反而是错的。

所以判据落在输出内容上：有没有 `ffmpeg version` 这个子串。老版本认，假壳不认。

## 回归补上这一块

原来的套件里一条 ffmpeg 挑选的用例都没有，这也是这类问题能漏过去的原因。这次加了 `tools\verify\locatetest.cpp`，由 `locate_regression.py` 造三种现场分别验：

- 假壳独占（`bin\` 放诱饵，PATH 清空）→ 必须跳过，回落到机器上真有的那个
- 零字节文件 → 必须跳过（连 `-version` 都不该跑）
- 真 ffmpeg 在场 → 必须精确命中，版本行对得上

已接进 `run-all.py`，现在一共 15 项。

## 其他

- 安装器里 ffmpeg 组件的说明「约 58MB」改成实际的 2.7MB，并说清不装会缺什么。
- 回归 15 项全过（154s），自测 0 失败。

## 校验

```
bilidown-1.0.5-portable-x64.zip  6d016bfe60d440558cd51d2ad652224ac4218cbb72137ebd980cf46bf0332f93
bilidown-1.0.5-Setup.exe         d2059ffa4a0fa158f8466f085aeade5e2bbf1a985fa65a94e33ca4fd316fd227
```
