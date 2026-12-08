bilidown-ce 1.0.2 便携版
=======================

解压到任意文件夹，双击 bilidown.exe 就能用。不写注册表，不装服务。

目录说明
--------
  bilidown.exe    主程序
  bin\ffmpeg.exe  用来合并音视频、转 mp3，缺了它下载会失败
  data\           第一次运行后自动生成：配置、登录态、任务列表、日志
  portable.txt    便携标记。删掉它，程序就改成往 %APPDATA% 存
  PRIVACY.md      会联网做什么、数据存在哪儿
  LICENSE         MIT

升级
----
  把新的 bilidown.exe 覆盖进来就行，data\ 里的东西不用动。

卸载
----
  直接删掉整个文件夹。

只支持 Windows 10 1809 及以上（x64）。
