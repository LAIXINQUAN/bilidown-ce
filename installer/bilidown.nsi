; ============================================================
;  bilidown 安装程序（NSIS 3.x）
;  编译：makensis /DAPP_VERSION=1.0.0 bilidown.nsi
;  产物：dist\bilidown-<版本>-Setup.exe
;
;  设计取舍：
;   - RequestExecutionLevel user → 装到 %LOCALAPPDATA%，全程不弹 UAC
;   - 单实例互斥名与 main.cpp 保持一致，安装前先问用户要不要关掉正在跑的
;   - 卸载默认保留 %APPDATA%\bilidown-native（配置和任务列表），
;     勾选才删。否则用户重装一次就丢队列。
; ============================================================

Unicode true
SetCompressor /SOLID lzma
SetCompressorDictSize 64

!define APP_NAME      "bilidown-ce"
!define APP_EXE       "bilidown.exe"
!define APP_PUBLISHER "LAQB"
!define APP_URL       "https://github.com/LAIXINQUAN/bilidown-ce"
!define APP_UNINSTKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\bilidown-ce"
!define APP_CLASS     "BiliDownNativeWnd"          ; 与 shell.cpp 的 BD_WNDCLASS 一致
!define APP_MUTEX     "bilidown-native-single-instance"

!ifndef APP_VERSION
  !define APP_VERSION "1.0.0"
!endif

; ---------- 路径：脚本在 installer\，仓库根在上层 ----------
!define ROOT      "${__FILEDIR__}\.."
!define SRC_EXE   "${ROOT}\build\out\bilidown.exe"
!define SRC_FFMPEG "${ROOT}\dist\bin\ffmpeg.exe"
!define OUT_FILE  "${ROOT}\dist\bilidown-${APP_VERSION}-Setup.exe"

Name "${APP_NAME} ${APP_VERSION}"
OutFile "${OUT_FILE}"
InstallDir "$LOCALAPPDATA\Programs\${APP_NAME}"
InstallDirRegKey HKCU "${APP_UNINSTKEY}" "InstallLocation"
RequestExecutionLevel user
BrandingText "${APP_NAME} ${APP_VERSION}"

VIProductVersion "${APP_VERSION}.0"
VIAddVersionKey "ProductName"     "${APP_NAME}"
VIAddVersionKey "ProductVersion"  "${APP_VERSION}"
VIAddVersionKey "FileVersion"     "${APP_VERSION}.0"
VIAddVersionKey "FileDescription" "${APP_NAME} 安装程序"
VIAddVersionKey "CompanyName"     "${APP_PUBLISHER}"
VIAddVersionKey "LegalCopyright"  "MIT License"

; ============================================================
!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "LogicLib.nsh"

!define MUI_ABORTWARNING
!define MUI_ICON   "${NSISDIR}\Contrib\Graphics\Icons\modern-install.ico"
!define MUI_UNICON "${NSISDIR}\Contrib\Graphics\Icons\modern-uninstall.ico"

!define MUI_WELCOMEPAGE_TITLE "${APP_NAME} ${APP_VERSION}"
!define MUI_WELCOMEPAGE_TEXT  "这是一个用 C++23 和 Direct2D 手写界面的 B 站下载器。$\r$\n$\r$\n单文件程序，不写系统目录、不注册服务，装完直接能用。配置保存在用户目录，卸载时默认保留。$\r$\n$\r$\n点「下一步」继续。"

!define MUI_LICENSEPAGE_TEXT_TOP "许可证协议（MIT）"
!define MUI_LICENSEPAGE_CHECKBOX
!define MUI_LICENSEPAGE_CHECKBOX_TEXT "我接受此协议"

!define MUI_FINISHPAGE_RUN "$INSTDIR\${APP_EXE}"
!define MUI_FINISHPAGE_RUN_TEXT "立即运行 ${APP_NAME}"
!define MUI_FINISHPAGE_SHOWREADME "${APP_URL}"
!define MUI_FINISHPAGE_SHOWREADME_TEXT "打开项目主页"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${ROOT}\LICENSE"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_UNPAGE_FINISH

!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_LANGUAGE "English"

; ============================================================
;  函数：正在运行就先问一句
; ============================================================
Function .onInit
  ; 已经在跑？（用 tasklist 判断，避免依赖插件）
  nsExec::ExecToStack 'cmd /c tasklist /FI "IMAGENAME eq ${APP_EXE}" /NH'
  Pop $0
  Pop $1
  ${If} $1 != ""
  ${AndIf} $1 != "INFO: No tasks are running which match the specified criteria."
    ; 静默安装不弹窗：MessageBox 在 /S 下会自动按 IDYES 走，直接关进程即可
    ${If} ${Silent}
      nsExec::ExecToStack 'cmd /c taskkill /IM ${APP_EXE} /F'
      Pop $0
      Pop $1
      Sleep 800
    ${Else}
      MessageBox MB_YESNO|MB_ICONQUESTION \
        "${APP_NAME} 正在运行。$\r$\n$\r$\n继续安装需要先把它关掉，关掉后未完成的下载会中断（下次启动会从断点续传）。$\r$\n$\r$\n现在关闭并继续安装？" \
        IDYES closeIt IDNO abortInstall
      abortInstall:
        Abort
      closeIt:
        nsExec::ExecToStack 'cmd /c taskkill /IM ${APP_EXE} /F'
        Pop $0
        Pop $1
        Sleep 800
    ${EndIf}
  ${EndIf}
FunctionEnd

; ============================================================
;  组件
; ============================================================
Section "主程序（必需）" SecMain
  SectionIn RO
  SetOutPath "$INSTDIR"
  SetOverwrite on
  File "${SRC_EXE}"

  ; 卸载信息
  WriteRegStr HKCU "${APP_UNINSTKEY}" "DisplayName"     "${APP_NAME}"
  WriteRegStr HKCU "${APP_UNINSTKEY}" "DisplayVersion"  "${APP_VERSION}"
  WriteRegStr HKCU "${APP_UNINSTKEY}" "Publisher"       "${APP_PUBLISHER}"
  WriteRegStr HKCU "${APP_UNINSTKEY}" "URLInfoAbout"    "${APP_URL}"
  WriteRegStr HKCU "${APP_UNINSTKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${APP_UNINSTKEY}" "DisplayIcon"     "$INSTDIR\${APP_EXE}"
  WriteRegStr HKCU "${APP_UNINSTKEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKCU "${APP_UNINSTKEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegDWORD HKCU "${APP_UNINSTKEY}" "NoModify" 1
  WriteRegDWORD HKCU "${APP_UNINSTKEY}" "NoRepair" 1

  WriteUninstaller "$INSTDIR\uninstall.exe"

  ; 开始菜单
  CreateDirectory "$SMPROGRAMS\${APP_NAME}"
  CreateShortcut "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}"
  CreateShortcut "$SMPROGRAMS\${APP_NAME}\卸载 ${APP_NAME}.lnk" "$INSTDIR\uninstall.exe"
  CreateShortcut "$DESKTOP\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}"
SectionEnd

Section "ffmpeg（混流 / 转 mp3 需要）" SecFFmpeg
  ${IfNot} ${FileExists} "${SRC_FFMPEG}"
    DetailPrint "跳过：打包时未找到 ${SRC_FFMPEG}"
    Abort
  ${EndIf}
  SetOutPath "$INSTDIR\bin"
  File "${SRC_FFMPEG}"
SectionEnd

Section /o "开机自动启动" SecAutostart
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "${APP_NAME}" '"$INSTDIR\${APP_EXE}"'
SectionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecMain}     "程序本体。必需。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecFFmpeg}   "音视频混流和转 mp3 用，约 2.7MB。不装也能下载和直拼 mp4，但用 ffmpeg 混流、转 mp3 会不可用（程序会提示去下载页装）。"
  !insertmacro MUI_DESCRIPTION_TEXT ${SecAutostart} "登录 Windows 后自动启动（最小化到托盘）。"
!insertmacro MUI_FUNCTION_DESCRIPTION_END

; ============================================================
;  卸载
; ============================================================
Function un.onInit
  ${IfNot} ${Silent}
    MessageBox MB_YESNO|MB_ICONQUESTION \
      "确定要卸载 ${APP_NAME}？$\r$\n$\r$\n你的下载文件和配置不会被删除。" \
      IDYES +2
    Abort
  ${EndIf}
FunctionEnd

Section "Uninstall"
  ; 上一次 1.0.0 的安装包误把文件装进了旧 Electron 版 bilidown 的目录，
  ; 这里把那些残留一并清掉，免得用户机器上永远躺着一堆 2023 年的 dll。
  Delete "$INSTDIR\resources.pak"
  Delete "$INSTDIR\icudtl.dat"
  Delete "$INSTDIR\d3dcompiler_47.dll"
  Delete "$INSTDIR\vulkan-1.dll"
  Delete "$INSTDIR\vk_swiftshader.dll"
  Delete "$INSTDIR\vk_swiftshader_icd.json"
  Delete "$INSTDIR\v8_context_snapshot.bin"
  Delete "$INSTDIR\snapshot_blob.bin"
  Delete "$INSTDIR\LICENSE.electron.txt"
  Delete "$INSTDIR\LICENSES.chromium.html"
  Delete "$INSTDIR\chrome_100_percent.pak"
  Delete "$INSTDIR\chrome_200_percent.pak"
  Delete "$INSTDIR\uninstallerIcon.ico"
  Delete "$INSTDIR\libEGL.dll"
  Delete "$INSTDIR\libGLESv2.dll"
  Delete "$INSTDIR\ffmpeg.dll"
  Delete "$INSTDIR\Uninstall bilidown.exe"
  RMDir /r "$INSTDIR\resources"
  Delete "$INSTDIR\${APP_EXE}"
  Delete "$INSTDIR\bin\ffmpeg.exe"
  Delete "$INSTDIR\uninstall.exe"
  RMDir  "$INSTDIR\bin"
  RMDir  "$INSTDIR"

  Delete "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk"
  Delete "$SMPROGRAMS\${APP_NAME}\卸载 ${APP_NAME}.lnk"
  RMDir  "$SMPROGRAMS\${APP_NAME}"
  Delete "$DESKTOP\${APP_NAME}.lnk"

  DeleteRegValue HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "${APP_NAME}"
  DeleteRegKey HKCU "${APP_UNINSTKEY}"

  ; 配置和任务列表默认保留，问一句再删。
  ; 静默卸载（/S）绝对不能走到 RMDir —— 没有交互时 NSIS 的 MessageBox
  ; 会自动返回 IDYES，等于悄悄清空用户的下载队列。
  ${IfNot} ${Silent}
    IfFileExists "$APPDATA\bilidown-native\*.*" 0 done
      MessageBox MB_YESNO|MB_ICONQUESTION \
        "要一并删除配置和下载任务列表吗？$\r$\n$\r$\n位置：$APPDATA\bilidown-native$\r$\n$\r$\n选「否」的话，以后重装还能接着用原来的设置和队列。" \
        IDNO done
      RMDir /r "$APPDATA\bilidown-native"
  ${EndIf}
  done:
SectionEnd
