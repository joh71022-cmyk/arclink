' ArcLink launcher: starts the server with no terminal window. The ArcLink dashboard window opens by itself;
' closing that window stops ArcLink.
Set sh = CreateObject("WScript.Shell")
Set fso = CreateObject("Scripting.FileSystemObject")
dir = fso.GetParentFolderName(WScript.ScriptFullName)
sh.CurrentDirectory = dir
node = "node"
If fso.FileExists(dir & "\bin\node.exe") Then
  ' packaged copy (installed or portable): everything it needs is in this folder
  node = """" & dir & "\bin\node.exe"""
ElseIf Not fso.FolderExists(dir & "\node_modules") Or Not fso.FileExists(dir & "\.setup-done") Then
  ' source copy, first run: install packages + firewall rules (needs one admin prompt), shown so errors are visible
  sh.Run "cmd /c """ & dir & "\setup.bat""", 1, True
End If
sh.Run "cmd /c """ & node & " server.js > """ & sh.ExpandEnvironmentStrings("%TEMP%") & "\arclink_server.log"" 2>&1""", 0, False
