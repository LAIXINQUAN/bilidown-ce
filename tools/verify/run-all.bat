@echo off
rem 全量回归的唯一入口。真正的逻辑在 run-all.py 里。
rem
rem 为什么 bat 只剩一层壳：步骤表、日志归档、历史记录、退化判定这些
rem 在 cmd 里写不动（%VAR% 在 if 块里不展开、错误码传递靠 errorlevel、
rem 拼 JSON 更是没法看）。逻辑放 Python，这里只负责找到 python 并转交参数，
rem 这样 `run-all --no-build` 这种用法在两个入口上行为一致。
setlocal

set HERE=%~dp0

where python >nul 2>&1
if errorlevel 1 (
  echo [ERROR] 找不到 python，回归脚本跑不了
  exit /b 2
)

set PYTHONIOENCODING=utf-8
python "%HERE%run-all.py" %*
exit /b %errorlevel%
