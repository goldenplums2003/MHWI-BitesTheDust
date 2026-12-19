#!/bin/sh
# 从本机 System32\winmm.dll 的导出表重新生成 winmm.def（全部转发给系统 winmm）。
set -e
cd "$(dirname "$0")"
objdump -p /c/Windows/System32/winmm.dll \
  | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p' | grep '\[' | awk '{print $NF}' \
  | grep -E '^[A-Za-z_][A-Za-z0-9_]*$' > winmm_names.tmp
{
  echo '; 由 gen_def.sh 从 C:\Windows\System32\winmm.dll 的导出表生成，全部转发给系统 winmm'
  echo 'LIBRARY winmm.dll'
  echo 'EXPORTS'
  while read -r n; do printf '  %s = "C:\\Windows\\System32\\winmm.%s"\n' "$n" "$n"; done < winmm_names.tmp
} > winmm.def
rm -f winmm_names.tmp
echo "winmm.def: $(grep -c 'winmm\.' winmm.def) 行"
