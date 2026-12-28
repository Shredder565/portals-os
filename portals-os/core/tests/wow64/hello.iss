[Setup]
AppName=Hello Inno
AppVersion=1.5
AppPublisher=Portals Tests
DefaultDirName={autopf}\Hello Inno
OutputDir=C:\T
OutputBaseFilename=hello-setup
UninstallDisplayIcon={app}\hello.exe
Compression=lzma2
SolidCompression=yes
[Tasks]
Name: one; Description: "A task for the list of check boxes"
Name: two; Description: "Another one"; Flags: unchecked
[Files]
Source: "D:\w32\hello.exe"; DestDir: "{app}"
Source: "D:\w32\hello.iss"; DestDir: "{app}\sub dir"
[Registry]
Root: HKLM; Subkey: "Software\Hello Inno"; ValueType: string; ValueName: "Path"; ValueData: "{app}"; Flags: uninsdeletekey
[Run]
Filename: "{app}\hello.exe"; Flags: runhidden
[Code]
function InitializeSetup(): Boolean;
begin
  Log('Pascal script runs, Win64=' + IntToStr(Ord(IsWin64)));
  Result := True;
end;
