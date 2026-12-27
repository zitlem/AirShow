; Single-file AirShow for Windows: a launcher carrying the portable folder.
; The first run unpacks it to %LOCALAPPDATA%\AirShow\app\<BUILD_ID>; later runs
; start that copy. Nothing is installed and no administrator rights are needed.
; Settings stay in the registry, so they carry over between versions.
;   makensis -DSRC=<portable folder> -DOUTFILE=<exe> -DBUILD_ID=<id> portable.nsi
Unicode true
!include "FileFunc.nsh"
!include "LogicLib.nsh"

!define ROOT "$LOCALAPPDATA\AirShow\app"

Name "AirShow"
OutFile "${OUTFILE}"
Icon "..\..\resources\icons\airshow.ico"
RequestExecutionLevel user
SilentInstall silent
SetCompressor /SOLID lzma

Section
  StrCpy $INSTDIR "${ROOT}\${BUILD_ID}"
  ; A second double-click waits here while the first one unpacks.
  System::Call 'kernel32::CreateMutex(p 0, i 0, t "AirShowUnpack") p .r1'
  System::Call 'kernel32::WaitForSingleObject(p r1, i -1)'
  SetOutPath "$INSTDIR"

  ${IfNot} ${FileExists} "$INSTDIR\.complete"
    ClearErrors
    File /r "${SRC}\*.*"
    ${If} ${Errors}
      MessageBox MB_ICONSTOP "AirShow could not be unpacked to $INSTDIR"
      Abort
    ${EndIf}
    ; Written last, so an interrupted unpack is redone next time.
    FileOpen $0 "$INSTDIR\.complete" w
    FileClose $0
  ${EndIf}

  ; Remove other versions. Renaming fails for one that is still running, which
  ; leaves it alone.
  RMDir /r "${ROOT}\.trash"
  FindFirst $0 $1 "${ROOT}\*"
  ${DoWhile} $1 != ""
    ${If} $1 != "."
    ${AndIf} $1 != ".."
    ${AndIf} $1 != ".trash"
    ${AndIf} $1 != "${BUILD_ID}"
      ClearErrors
      Rename "${ROOT}\$1" "${ROOT}\.trash"
      ${IfNot} ${Errors}
        RMDir /r "${ROOT}\.trash"
      ${EndIf}
    ${EndIf}
    FindNext $0 $1
  ${Loop}
  FindClose $0

  ${GetParameters} $0
  Exec '"$INSTDIR\airshow.exe" $0'
SectionEnd
