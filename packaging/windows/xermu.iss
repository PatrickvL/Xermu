; Xermu installer (Inno Setup 6).  Built by release.yml from the files the
; .zip holds (cmake --install of the xermu component), without its data
; folder: an installed copy keeps its data folder per user,
; %APPDATA%\Xermu\Xermu\data (src/main.cpp find_data_root).
;   iscc /DAppVersion=<version> /DSourceDir=<staged files> /DOutputDir=<dir> xermu.iss
; Installs per user (no administrator rights) unless "all users" is chosen.

#ifndef AppVersion
  #define AppVersion "dev"
#endif
#ifndef SourceDir
  #define SourceDir "..\..\build\stage"
#endif
#ifndef OutputDir
  #define OutputDir "."
#endif

[Setup]
AppId={{6F3D2A4E-8B1C-4E57-9A0D-2C7B5E1F4A93}
AppName=Xermu
AppVersion={#AppVersion}
AppPublisher=Xermu
AppPublisherURL=https://patrickvl.github.io/Xermu/
AppSupportURL=https://github.com/PatrickvL/Xermu/issues
DefaultDirName={autopf}\Xermu
DefaultGroupName=Xermu
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog commandline
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
ChangesAssociations=yes
LicenseFile={#SourceDir}\LICENSE
SetupIconFile=xermu.ico
UninstallDisplayIcon={app}\xermu.exe
OutputDir={#OutputDir}
OutputBaseFilename=xermu-{#AppVersion}-windows-x86_64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked
Name: "assoc"; Description: "Open Xbox titles and disc images (.xbe, .xiso, .cci; also .iso, .cso, .chd) with Xermu"; GroupDescription: "File associations:"; Flags: unchecked

[Files]
Source: "{#SourceDir}\xermu.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\LICENSE"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\Xermu"; Filename: "{app}\xermu.exe"
Name: "{autodesktop}\Xermu"; Filename: "{app}\xermu.exe"; Tasks: desktopicon

; Associations go to HKCU (per user) or HKLM (all users).  The Xbox-only
; types (.xbe, .xiso, .cci) open with Xermu.  .iso, .cso and .chd belong to
; other programs too (Windows mounts .iso; PSP emulators read .cso; MAME and
; others read .chd), so those only get Xermu in their "Open with" list.
; Archives (.zip, .7z and the like) are not associated.
[Registry]
Root: HKA; Subkey: "Software\Classes\Xermu.Title"; ValueType: string; ValueName: ""; ValueData: "Xermu title"; Flags: uninsdeletekey; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Xermu.Title\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "{app}\xermu.exe,0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Xermu.Title\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\xermu.exe"" ""%1"""; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.xbe"; ValueType: string; ValueName: ""; ValueData: "Xermu.Title"; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.xiso"; ValueType: string; ValueName: ""; ValueData: "Xermu.Title"; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.cci"; ValueType: string; ValueName: ""; ValueData: "Xermu.Title"; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.xbe\OpenWithProgids"; ValueType: string; ValueName: "Xermu.Title"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.xiso\OpenWithProgids"; ValueType: string; ValueName: "Xermu.Title"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.cci\OpenWithProgids"; ValueType: string; ValueName: "Xermu.Title"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc
; These keep their own handler: only their empty keys are removed on uninstall
; (each listed before its subkey, since the uninstaller works through the
; entries in reverse).
Root: HKA; Subkey: "Software\Classes\.iso"; Flags: uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.iso\OpenWithProgids"; ValueType: string; ValueName: "Xermu.Title"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.cso"; Flags: uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.cso\OpenWithProgids"; ValueType: string; ValueName: "Xermu.Title"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.chd"; Flags: uninsdeletekeyifempty; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.chd\OpenWithProgids"; ValueType: string; ValueName: "Xermu.Title"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: assoc

[Run]
Filename: "{app}\xermu.exe"; Description: "{cm:LaunchProgram,Xermu}"; Flags: nowait postinstall skipifsilent
