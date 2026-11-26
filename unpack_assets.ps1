# Unpacks every .vpp_xbox2 packfile into assets\<pack name>. Needs Python (winget install Python.Python.3.12).
try {
Set-Location $PSScriptRoot
Get-ChildItem "..\Saints Row (World) (En,Fr,De,Es,It)\packfiles\*.vpp_xbox2" | ForEach-Object {
  python -I tools\vpp_unpack.py $_.FullName ("assets\" + $_.BaseName)
}
} finally { Set-Location $PSScriptRoot }   # always end back in the SR-PC-Kit folder
