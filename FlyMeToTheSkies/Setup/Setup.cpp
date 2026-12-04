/*
FlyMeToTheSkies installer.

	FlyMeToTheSkiesSetup.exe              installs the application for the current user (no admin rights needed)
	Uninstall.exe /uninstall              removes it (this is the same program, copied to the install folder)

The application exe is embedded as a resource. SimConnect is linked statically into it, so the only
external requirement is the Microsoft Visual C++ Redistributable (x64). The installer does not ship it:
when it is missing or too old, it tells the user and offers to open Microsoft's download page.
*/

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <string>

#include "setup_resource.h"

#pragma comment(lib, "Comctl32.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Version.lib")
#pragma comment(lib, "Advapi32.lib")

// Common Controls v6, required by TaskDialogIndirect
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

const wchar_t* APP_NAME = L"FlyMeToTheSkies";
const wchar_t* APP_VERSION = L"1.0.0";
const wchar_t* APP_EXE = L"FlyMeToTheSkies.exe";
const wchar_t* UNINSTALL_EXE = L"Uninstall.exe";
const wchar_t* APP_WINDOW_CLASS = L"FlyMeToTheSkiesWindow";
const WPARAM APP_QUIT_COMMAND = 111;	// IDC_QUIT in the application

const wchar_t* UNINSTALL_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\FlyMeToTheSkies";
const wchar_t* SETTINGS_KEY = L"Software\\FlyMeToTheSkies";
const wchar_t* RUNTIME_KEY = L"SOFTWARE\\Microsoft\\VisualStudio\\14.0\\VC\\Runtimes\\x64";
const wchar_t* RUNTIME_URL = L"https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist";

// The application is built with the same toolset as this installer, and the Redistributable must be
// at least that version (e.g. toolset 14.51 needs runtime 14.51 or later)
const DWORD REQUIRED_RUNTIME_MAJOR = 14;
const DWORD REQUIRED_RUNTIME_MINOR = _MSC_VER - 1900;

const int ID_INSTALL = 100;
const int ID_OPEN_PAGE = 101;
const int ID_UNINSTALL = 102;

HICON g_hIcon = NULL;

#pragma region Helpers

std::wstring KnownFolder(REFKNOWNFOLDERID id)
{
	PWSTR path = nullptr;
	std::wstring result;
	if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, NULL, &path)))
		result = path;
	CoTaskMemFree(path);
	return result;
}

std::wstring InstallDir()
{
	return KnownFolder(FOLDERID_UserProgramFiles) + L"\\" + APP_NAME;	// %LOCALAPPDATA%\Programs\FlyMeToTheSkies
}

std::wstring StartMenuShortcut()
{
	return KnownFolder(FOLDERID_Programs) + L"\\" + APP_NAME + L".lnk";
}

std::wstring DesktopShortcut()
{
	return KnownFolder(FOLDERID_Desktop) + L"\\" + APP_NAME + L".lnk";
}

std::wstring ModulePath()
{
	wchar_t path[MAX_PATH] = L"";
	GetModuleFileNameW(NULL, path, MAX_PATH);
	return path;
}

std::wstring Format(const wchar_t* format, ...)
{
	wchar_t buffer[2048];
	va_list args;
	va_start(args, format);
	vswprintf_s(buffer, format, args);
	va_end(args);
	return buffer;
}

struct DialogResult
{
	int button = IDCANCEL;
	bool checked = false;
};

// Task dialog with optional custom buttons and an optional check box
DialogResult ShowDialog(const std::wstring& title, const std::wstring& content, PCWSTR icon,
	const TASKDIALOG_BUTTON* buttons, UINT buttonCount, TASKDIALOG_COMMON_BUTTON_FLAGS commonButtons,
	const wchar_t* checkBox = nullptr, bool checkedByDefault = false, bool commandLinks = false)
{
	TASKDIALOGCONFIG config = { sizeof(config) };
	config.hInstance = GetModuleHandleW(NULL);
	config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
	if (commandLinks)
		config.dwFlags |= TDF_USE_COMMAND_LINKS;
	if (checkedByDefault)
		config.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
	if (g_hIcon && icon == nullptr)
	{
		config.dwFlags |= TDF_USE_HICON_MAIN;
		config.hMainIcon = g_hIcon;
	}
	else
	{
		config.pszMainIcon = icon;
	}
	config.pszWindowTitle = APP_NAME;
	config.pszMainInstruction = title.c_str();
	config.pszContent = content.c_str();
	config.pButtons = buttons;
	config.cButtons = buttonCount;
	config.dwCommonButtons = commonButtons;
	config.pszVerificationText = checkBox;

	DialogResult result;
	BOOL checked = FALSE;
	if (SUCCEEDED(TaskDialogIndirect(&config, &result.button, NULL, &checked)))
		result.checked = checked != FALSE;
	return result;
}

void ShowError(const std::wstring& title, const std::wstring& content)
{
	ShowDialog(title, content, TD_ERROR_ICON, nullptr, 0, TDCBF_OK_BUTTON);
}

bool WriteResourceToFile(int id, const std::wstring& path)
{
	HRSRC res = FindResourceW(NULL, MAKEINTRESOURCEW(id), RT_RCDATA);
	HGLOBAL handle = res ? LoadResource(NULL, res) : NULL;
	const void* data = handle ? LockResource(handle) : nullptr;
	DWORD size = res ? SizeofResource(NULL, res) : 0;
	if (!data || size == 0)
		return false;

	HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return false;

	DWORD written = 0;
	bool ok = WriteFile(file, data, size, &written, NULL) && written == size;
	CloseHandle(file);
	return ok;
}

bool CreateShortcut(const std::wstring& linkPath, const std::wstring& target, const std::wstring& workingDir)
{
	IShellLinkW* link = nullptr;
	if (FAILED(CoCreateInstance(CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))))
		return false;

	link->SetPath(target.c_str());
	link->SetWorkingDirectory(workingDir.c_str());
	link->SetIconLocation(target.c_str(), 0);
	link->SetDescription(L"Aircraft position and navigation data from MSFS 2024 as a local web API");

	bool ok = false;
	IPersistFile* file = nullptr;
	if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))))
	{
		ok = SUCCEEDED(file->Save(linkPath.c_str(), TRUE));
		file->Release();
	}
	link->Release();
	return ok;
}

void SetString(HKEY key, const wchar_t* name, const std::wstring& value)
{
	RegSetValueExW(key, name, 0, REG_SZ, (const BYTE*)value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t)));
}

void SetDword(HKEY key, const wchar_t* name, DWORD value)
{
	RegSetValueExW(key, name, 0, REG_DWORD, (const BYTE*)&value, sizeof(value));
}

// Asks the running application to quit (its Quit button) and waits for it
bool CloseRunningApp(const wchar_t* action)
{
	HWND hWnd = FindWindowW(APP_WINDOW_CLASS, NULL);
	if (!hWnd)
		return true;

	TASKDIALOG_BUTTON buttons[] = { { IDOK, L"Close it and continue" } };
	DialogResult r = ShowDialog(L"FlyMeToTheSkies is running",
		Format(L"It has to be closed to %s.", action), TD_WARNING_ICON, buttons, 1, TDCBF_CANCEL_BUTTON);
	if (r.button != IDOK)
		return false;

	DWORD pid = 0;
	GetWindowThreadProcessId(hWnd, &pid);
	HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
	PostMessageW(hWnd, WM_COMMAND, APP_QUIT_COMMAND, 0);
	bool closed = true;
	if (process)
	{
		closed = WaitForSingleObject(process, 10000) == WAIT_OBJECT_0;
		CloseHandle(process);
	}
	if (!closed)
		ShowError(L"FlyMeToTheSkies did not close", L"Close it from its tray icon (right click, Exit) and run this again.");
	return closed;
}

#pragma endregion

#pragma region Visual C++ runtime

struct RuntimeStatus
{
	bool installed = false;
	DWORD major = 0;
	DWORD minor = 0;

	bool IsRecentEnough() const
	{
		return installed && (major > REQUIRED_RUNTIME_MAJOR || (major == REQUIRED_RUNTIME_MAJOR && minor >= REQUIRED_RUNTIME_MINOR));
	}
};

bool ReadFileVersion(const std::wstring& path, DWORD& major, DWORD& minor)
{
	DWORD handle = 0;
	DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
	if (size == 0)
		return false;

	std::string data(size, '\0');
	VS_FIXEDFILEINFO* info = nullptr;
	UINT len = 0;
	if (!GetFileVersionInfoW(path.c_str(), 0, size, &data[0]) ||
		!VerQueryValueW(data.data(), L"\\", (void**)&info, &len) || !info)
		return false;

	major = HIWORD(info->dwFileVersionMS);
	minor = LOWORD(info->dwFileVersionMS);
	return true;
}

// The Redistributable registers itself under VC\Runtimes\x64. As a fallback, looks at the DLLs in System32.
RuntimeStatus GetRuntimeStatus()
{
	RuntimeStatus status;

	for (REGSAM view : { KEY_WOW64_64KEY, KEY_WOW64_32KEY })
	{
		HKEY key;
		if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, RUNTIME_KEY, 0, KEY_READ | view, &key) != ERROR_SUCCESS)
			continue;

		DWORD installed = 0, major = 0, minor = 0, size = sizeof(DWORD);
		RegQueryValueExW(key, L"Installed", NULL, NULL, (BYTE*)&installed, &size);
		size = sizeof(DWORD);
		RegQueryValueExW(key, L"Major", NULL, NULL, (BYTE*)&major, &size);
		size = sizeof(DWORD);
		RegQueryValueExW(key, L"Minor", NULL, NULL, (BYTE*)&minor, &size);
		RegCloseKey(key);

		if (installed == 1)
		{
			RuntimeStatus found = { true, major, minor };
			if (!status.installed || found.IsRecentEnough())
				status = found;
		}
	}

	if (!status.IsRecentEnough())
	{
		std::wstring system = KnownFolder(FOLDERID_System);
		DWORD major1, minor1, major2, minor2;
		if (ReadFileVersion(system + L"\\msvcp140.dll", major1, minor1) &&
			ReadFileVersion(system + L"\\vcruntime140_1.dll", major2, minor2))
		{
			RuntimeStatus files = { true, major1, min(minor1, minor2) };
			if (files.IsRecentEnough() || !status.installed)
				status = files;
		}
	}

	return status;
}

// Returns true when the runtime is ready
bool CheckRuntime()
{
	RuntimeStatus status = GetRuntimeStatus();
	if (status.IsRecentEnough())
		return true;

	std::wstring problem = status.installed
		? Format(L"This PC has version %u.%u, which is too old.", status.major, status.minor)
		: std::wstring(L"It is not installed on this PC.");

	TASKDIALOG_BUTTON buttons[] =
	{
		{ ID_OPEN_PAGE, L"Open the download page\nDownload and run vc_redist.x64.exe (X64) from Microsoft's website." },
		{ IDCANCEL, L"Not now\nYou can install it later. FlyMeToTheSkies will not start without it." },
	};
	DialogResult r = ShowDialog(L"Microsoft Visual C++ Redistributable needed",
		Format(L"FlyMeToTheSkies needs the Microsoft Visual C++ Redistributable (x64), version %u.%u or later. %s\n\nDo you want to install it now?",
			REQUIRED_RUNTIME_MAJOR, REQUIRED_RUNTIME_MINOR, problem.c_str()),
		TD_WARNING_ICON, buttons, _countof(buttons), 0, nullptr, false, true);

	if (r.button == ID_OPEN_PAGE)
		ShellExecuteW(NULL, L"open", RUNTIME_URL, NULL, NULL, SW_SHOWNORMAL);
	return false;
}

#pragma endregion

#pragma region Install

int Install()
{
	std::wstring dir = InstallDir();
	std::wstring appPath = dir + L"\\" + APP_EXE;
	std::wstring uninstallPath = dir + L"\\" + UNINSTALL_EXE;

	TASKDIALOG_BUTTON buttons[] = { { ID_INSTALL, L"Install" } };
	DialogResult welcome = ShowDialog(Format(L"Install FlyMeToTheSkies %s", APP_VERSION),
		Format(L"FlyMeToTheSkies reads your aircraft position and navigation data from Microsoft Flight Simulator 2024 "
			L"and serves them as a local web API.\n\nIt will be installed for your user in:\n%s", dir.c_str()),
		nullptr, buttons, 1, TDCBF_CANCEL_BUTTON, L"Create a desktop shortcut", true);
	if (welcome.button != ID_INSTALL)
		return 1;

	if (!CloseRunningApp(L"update it"))
		return 1;

	SHCreateDirectoryExW(NULL, dir.c_str(), NULL);
	if (!WriteResourceToFile(IDR_APPEXE, appPath))
	{
		ShowError(L"The installation failed", Format(L"Could not write %s.", appPath.c_str()));
		return 1;
	}

	// This same program, used to uninstall
	if (_wcsicmp(ModulePath().c_str(), uninstallPath.c_str()) != 0)
		CopyFileW(ModulePath().c_str(), uninstallPath.c_str(), FALSE);

	CreateShortcut(StartMenuShortcut(), appPath, dir);
	if (welcome.checked)
		CreateShortcut(DesktopShortcut(), appPath, dir);
	else
		DeleteFileW(DesktopShortcut().c_str());

	// Entry in Settings > Apps
	HKEY key;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, UNINSTALL_KEY, 0, NULL, 0, KEY_WRITE, NULL, &key, NULL) == ERROR_SUCCESS)
	{
		WIN32_FILE_ATTRIBUTE_DATA attr = {};
		GetFileAttributesExW(appPath.c_str(), GetFileExInfoStandard, &attr);

		SetString(key, L"DisplayName", APP_NAME);
		SetString(key, L"DisplayVersion", APP_VERSION);
		SetString(key, L"Publisher", APP_NAME);
		SetString(key, L"DisplayIcon", appPath);
		SetString(key, L"InstallLocation", dir);
		SetString(key, L"UninstallString", L"\"" + uninstallPath + L"\" /uninstall");
		SetDword(key, L"EstimatedSize", (attr.nFileSizeLow + 1023) / 1024 + 300);
		SetDword(key, L"NoModify", 1);
		SetDword(key, L"NoRepair", 1);
		RegCloseKey(key);
	}

	bool runtimeReady = CheckRuntime();

	if (runtimeReady)
	{
		DialogResult done = ShowDialog(L"FlyMeToTheSkies has been installed",
			L"You'll find it in the Start menu.", TD_INFORMATION_ICON, nullptr, 0, TDCBF_CLOSE_BUTTON,
			L"Start FlyMeToTheSkies now", true);
		if (done.checked)
			ShellExecuteW(NULL, L"open", appPath.c_str(), NULL, dir.c_str(), SW_SHOWNORMAL);
	}
	else
	{
		ShowDialog(L"FlyMeToTheSkies has been installed",
			L"Install the Microsoft Visual C++ Redistributable (x64) before starting it. "
			L"Then you'll find FlyMeToTheSkies in the Start menu.",
			TD_INFORMATION_ICON, nullptr, 0, TDCBF_CLOSE_BUTTON);
	}
	return 0;
}

#pragma endregion

#pragma region Uninstall

std::wstring InstalledDir()
{
	wchar_t dir[MAX_PATH] = L"";
	DWORD size = sizeof(dir);
	if (RegGetValueW(HKEY_CURRENT_USER, UNINSTALL_KEY, L"InstallLocation", RRF_RT_REG_SZ, NULL, dir, &size) == ERROR_SUCCESS && dir[0])
		return dir;
	return InstallDir();
}

int Uninstall()
{
	std::wstring dir = InstalledDir();

	TASKDIALOG_BUTTON buttons[] = { { ID_UNINSTALL, L"Uninstall" } };
	DialogResult confirm = ShowDialog(L"Uninstall FlyMeToTheSkies?",
		Format(L"FlyMeToTheSkies will be removed from:\n%s", dir.c_str()),
		nullptr, buttons, 1, TDCBF_CANCEL_BUTTON, L"Also remove its settings (the saved port)", true);
	if (confirm.button != ID_UNINSTALL)
		return 1;

	if (!CloseRunningApp(L"uninstall it"))
		return 1;

	DeleteFileW(StartMenuShortcut().c_str());
	DeleteFileW(DesktopShortcut().c_str());
	DeleteFileW((dir + L"\\" + APP_EXE).c_str());
	RegDeleteTreeW(HKEY_CURRENT_USER, UNINSTALL_KEY);
	if (confirm.checked)
		RegDeleteTreeW(HKEY_CURRENT_USER, SETTINGS_KEY);

	std::wstring uninstallPath = dir + L"\\" + UNINSTALL_EXE;
	if (_wcsicmp(ModulePath().c_str(), uninstallPath.c_str()) == 0)
	{
		// A running exe cannot delete itself: a hidden command removes it, and the then empty folder, once this process has ended
		std::wstring command = L"cmd.exe /c ping -n 3 127.0.0.1 >nul & del /f /q \"" + uninstallPath + L"\" & rmdir \"" + dir + L"\"";
		STARTUPINFOW si = { sizeof(si) };
		PROCESS_INFORMATION pi = {};
		std::wstring mutableCommand = command;
		if (CreateProcessW(NULL, &mutableCommand[0], NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
		{
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
		}
	}
	else
	{
		DeleteFileW(uninstallPath.c_str());
		RemoveDirectoryW(dir.c_str());
	}

	ShowDialog(L"FlyMeToTheSkies has been uninstalled", L"", TD_INFORMATION_ICON, nullptr, 0, TDCBF_CLOSE_BUTTON);
	return 0;
}

#pragma endregion

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int)
{
	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	LoadIconWithScaleDown(hInstance, MAKEINTRESOURCEW(IDI_SETUP), 48, 48, &g_hIcon);

	bool uninstall = lpCmdLine && (wcsstr(lpCmdLine, L"/uninstall") || wcsstr(lpCmdLine, L"-uninstall"));
	int result = uninstall ? Uninstall() : Install();

	if (g_hIcon)
		DestroyIcon(g_hIcon);
	CoUninitialize();
	return result;
}
