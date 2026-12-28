' SPDX-License-Identifier: LGPL-2.1-or-later
' Objects for scripts: files, the shell, programs, shortcuts, the registry.
' cscript //nologo scripts.vbs <empty directory> [other arguments]
Option Explicit

Dim checks, failures, base, fso, sh, wsh_

Sub Check(ok, text)
  checks = checks + 1
  If Not ok Then
    failures = failures + 1
    WScript.StdErr.WriteLine "failed: " & text
  End If
End Sub

Sub Same(value, expected, text)
  Check VarType(value) = VarType(expected) Or VarType(expected) = vbInteger, text & " is a " & TypeName(value) & " instead of a " & TypeName(expected)
  Check value = expected, text & " is [" & value & "] instead of [" & expected & "]"
End Sub

Sub WriteFile(name, text)
  Dim f
  Set f = fso.CreateTextFile(name, True)
  f.Write text
  f.Close
End Sub

Function ReadFile(name)
  Dim f
  Set f = fso.OpenTextFile(name)
  ReadFile = f.ReadAll
  f.Close
End Function

Sub TestArguments()
  Dim a, s
  For Each a In WScript.Arguments.Unnamed : s = s & a & ";" : Next
  Same s, base & ";two words;", "unnamed arguments"
  s = ""
  For Each a In WScript.Arguments.Named : s = s & a & ";" : Next
  Same s, "name;on;off;", "named arguments"
  Same WScript.Arguments.Named("NAME"), "value", "/name:value"
  Same WScript.Arguments.Named("on"), True, "/on+"
  Same WScript.Arguments.Named("off"), False, "/off-"
  Same WScript.StdIn.ReadLine, "input", "line from stdin"
  Same WScript.StdIn.AtEndOfStream, True, "end of stdin"
End Sub

Sub TestFiles()
  Dim f, d, n
  fso.CreateFolder base & "\files"
  WriteFile base & "\files\one.txt", "first" & vbCrLf & "second" & vbCrLf
  Set f = fso.OpenTextFile(base & "\files\one.txt", 8) : f.WriteLine "third" : f.Close
  Set f = fso.OpenTextFile(base & "\files\one.txt")
  n = 0
  Do Until f.AtEndOfStream : f.SkipLine : n = n + 1 : Loop
  f.Close
  Same n, 3, "number of lines"
  Set f = fso.GetFile(base & "\files\one.txt")
  Same (f.Size), 22, "size"
  Same f.ParentFolder.Name, "files", "parent folder"
  Check Abs(Now - f.DateLastModified) < 0.1, "wrong time " & f.DateLastModified
  f.Attributes = f.Attributes Or 1
  Same fso.GetFile(f.Path).Attributes And 1, 1, "read-only attribute"
  f.Copy base & "\files\two.txt"
  Set d = fso.GetFolder(base & "\files")
  Same d.Files.Count, 2, "number of files"
  d.SubFolders.Add "sub"
  Same d.SubFolders.Count, 1, "number of folders"
  Same (d.Size), 44, "size of the folder"
  f.Name = "renamed.txt"
  Same fso.FileExists(base & "\files\renamed.txt"), True, "renamed file"
  d.Delete True
  Same fso.FolderExists(base & "\files"), False, "deleted folder"
  On Error Resume Next
  fso.GetFile base & "\none"
  Same Err.Number, 53, "error for a missing file"
End Sub

Sub TestShell()
  Dim from, dest, item, names
  fso.CreateFolder base & "\from"
  fso.CreateFolder base & "\from\sub"
  fso.CreateFolder base & "\to"
  WriteFile base & "\from\one.txt", "hello"
  WriteFile base & "\from\two.dat", String(3000, "x")
  WriteFile base & "\from\sub\three.txt", "3"
  Set from = sh.NameSpace(base & "\from")
  Same from.Items.Count, 3, "number of items"
  For Each item In from.Items : names = names & item.Name & "," & item.IsFolder & "," & item.Size & ";" : Next
  Same names, "sub,True,0;one.txt,False,5;two.dat,False,3000;", "items"
  Same from.ParentFolder.Self.Path, base, "parent folder"
  Same from.GetDetailsOf(Nothing, 0), "Name", "first column"
  Same from.GetDetailsOf(from.ParseName("two.dat"), 1), "2.92 KB", "size as text"
  Set dest = sh.NameSpace(base & "\to")
  dest.CopyHere from.Items, 4 + 16
  Same ReadFile(base & "\to\one.txt") & ReadFile(base & "\to\sub\three.txt"), "hello3", "copied files"
  sh.NameSpace(base & "\to\sub").MoveHere base & "\to\two.dat"
  Same fso.FileExists(base & "\to\two.dat"), False, "old place of the file"
  Same fso.FileExists(base & "\to\sub\two.dat"), True, "new place of the file"
  Set item = dest.ParseName("one.txt")
  item.Name = "renamed.txt"
  Same item.Path, base & "\to\renamed.txt", "path after a new name"
  item.ModifyDate = #1/2/2003 04:05:06#
  Same fso.GetFile(item.Path).DateLastModified, #1/2/2003 04:05:06#, "date"
  Same sh.NameSpace(base & "\none") Is Nothing, True, "missing folder"
  Same sh.NameSpace(36).Self.Path, wsh_.ExpandEnvironmentStrings("%windir%"), "Windows folder"
End Sub

Sub TestShortcuts()
  Dim l
  WriteFile base & "\target.txt", "x"
  Set l = wsh_.CreateShortcut(base & "\x.lnk")
  l.TargetPath = base & "\target.txt" : l.Arguments = "a b" : l.Description = "what"
  l.WorkingDirectory = base : l.IconLocation = "shell32.dll,3" : l.Hotkey = "ALT+CTRL+F" : l.WindowStyle = 7
  l.Save
  Set l = wsh_.CreateShortcut(base & "\x.lnk")
  Same l.TargetPath & "|" & l.Arguments & "|" & l.Description & "|" & l.IconLocation & "|" & l.WindowStyle, _
       base & "\target.txt|a b|what|shell32.dll,3|7", "shortcut"
  Set l = sh.NameSpace(base).ParseName("x.lnk").GetLink
  Same l.Path & "|" & l.WorkingDirectory, base & "\target.txt|" & base, "link"
  Set l = wsh_.CreateShortcut(base & "\x.url") : l.TargetPath = "http://localhost/" : l.Save
  Same wsh_.CreateShortcut(base & "\x.url").TargetPath, "http://localhost/", "internet shortcut"
End Sub

' compressed folders, with the usual way to create one
Sub TestArchives()
  Dim zip, file, item, names, folder
  zip = base & "\files.zip"
  Set file = fso.CreateTextFile(zip, True)
  file.Write "PK" & Chr(5) & Chr(6) & String(18, vbNullChar)
  file.Close
  fso.CreateFolder base & "\tozip"
  fso.CreateFolder base & "\tozip\sub"
  WriteFile base & "\tozip\first.txt", "the first file"
  WriteFile base & "\tozip\sub\second.txt", String(100000, "x")
  WriteFile base & "\third.txt", "third"

  Set folder = sh.NameSpace(zip)
  Check Not folder Is Nothing, "an archive is a folder"
  If folder Is Nothing Then Exit Sub
  Same folder.Items.Count, 0, "empty archive"
  folder.CopyHere base & "\tozip"
  folder.CopyHere base & "\third.txt"
  Same folder.Items.Count, 2, "items of the archive"
  Check fso.GetFile(zip).Size < 5000, "files are compressed"

  names = ""
  For Each item In sh.NameSpace(zip).Items
    names = names & item.Name & IIf_(item.IsFolder, "/", "") & " "
  Next
  Same names, "tozip/ third.txt ", "names in the archive"
  Set item = sh.NameSpace(zip).ParseName("tozip\sub\second.txt")
  Check Not item Is Nothing, "path in the archive"
  If Not item Is Nothing Then Same item.Size, 100000, "size of a file in the archive"
  Check sh.NameSpace(zip).ParseName("nosuchfile") Is Nothing, "missing file in the archive"

  ' the same name again replaces the file
  WriteFile base & "\third.txt", "changed"
  sh.NameSpace(zip).CopyHere base & "\third.txt", 16
  Same sh.NameSpace(zip).Items.Count, 2, "items after replacing one"

  fso.CreateFolder base & "\unzipped"
  sh.NameSpace(base & "\unzipped").CopyHere sh.NameSpace(zip).Items, 4 + 16
  Same ReadFile(base & "\unzipped\tozip\first.txt"), "the first file", "first file"
  Same ReadFile(base & "\unzipped\tozip\sub\second.txt"), String(100000, "x"), "second file"
  Same ReadFile(base & "\unzipped\third.txt"), "changed", "replaced file"
End Sub

Function IIf_(condition, yes, no)
  If condition Then IIf_ = yes Else IIf_ = no
End Function

Sub TestPrograms()
  Dim e, text
  Same wsh_.Run("cmd /c exit 9", 0, True), 9, "exit code of Run"
  Set e = wsh_.Exec("cmd /c findstr pipes")
  e.StdIn.WriteLine "through pipes" : e.StdIn.Close
  text = e.StdOut.ReadAll
  Same Replace(text, vbCrLf, "|"), "through pipes|", "output of Exec"
  Do While e.Status = 0 : WScript.Sleep 20 : Loop
  Same e.ExitCode, 0, "exit code of Exec"
  Set e = wsh_.Exec("cmd /c exit 4")
  Do While e.Status = 0 : WScript.Sleep 20 : Loop
  Same e.ExitCode, 4, "exit code of Exec"
  On Error Resume Next
  wsh_.Run "nosuchprogram", 0, True
  Check Err.Number <> 0, "no error for a missing program"
End Sub

Sub TestRegistry()
  Const key = "HKCU\Software\lsw-scripts\"
  Dim v
  wsh_.RegWrite key & "text", "%windir%", "REG_EXPAND_SZ"
  wsh_.RegWrite key & "number", 7, "REG_DWORD"
  Same wsh_.RegRead(key & "number"), 7, "number in the registry"
  Same LCase(wsh_.ExpandEnvironmentStrings("%windir%")), LCase(wsh_.RegRead(key & "text")), "text in the registry"
  wsh_.RegDelete key & "text" : wsh_.RegDelete key & "number" : wsh_.RegDelete key
  On Error Resume Next
  v = wsh_.RegRead(key & "number")
  Check Err.Number <> 0, "the value is still there"
  Err.Clear
  wsh_.Environment("PROCESS")("lsw_test") = "yes"
  Same wsh_.ExpandEnvironmentStrings("%lsw_test%"), "yes", "environment variable"
End Sub

Sub TestLanguage()
  Dim re, x
  ExecuteGlobal "Function Twice(n) : Twice = 2 * n : End Function"
  Same Eval("Twice(4) + 1"), 9, "Eval"
  Set re = New RegExp
  re.Pattern = "(\w+)@(\w+)" : re.Global = True
  Same re.Replace("a@b c@d", "$2 at $1"), "b at a d at c", "RegExp"
  Same FormatNumber(1234.5, 2, , , 0), "1234.50", "FormatNumber"
  Same DateAdd("s", 1000000000, #1970-01-01#), #2001-09-09 01:46:40#, "Unix time"
  On Error Resume Next
  x = 1 \ 0
  Same Err.Number, 11, "division by zero"
End Sub

checks = 0 : failures = 0
base = WScript.Arguments(0)
Set fso = CreateObject("Scripting.FileSystemObject")
Set sh = CreateObject("Shell.Application")
Set wsh_ = CreateObject("WScript.Shell")
TestArguments
TestFiles
TestShell
TestArchives
TestShortcuts
TestPrograms
TestRegistry
TestLanguage
WScript.Echo checks & " checks, " & failures & " failures"
WScript.Quit failures
