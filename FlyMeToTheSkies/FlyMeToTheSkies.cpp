#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <string>
#include <stdlib.h>
#include <cmath>

#include <mutex>
#include <thread>
#include <atomic>

#include "SimConnect.h"
#include "NavData.h"
#include "resource.h"

#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Comctl32.lib")
#pragma comment(lib, "Shell32.lib")

// Common Controls v6, required by the SysLink control
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

/*
Window that reads the user's aircraft position from MSFS 2024 every second,
shows it and publishes it as an HTTP API:

	GET http://localhost:8080/api/position

	{"connected":true,"valid":true,"latitude":40.471926,"longitude":-3.562640,...}

It also serves waypoints, airways, SIDs, STARs and approaches from the simulator's
navigation database (see NavData.h).

Usage: FlyMeToTheSkies.exe [port]
*/

const wchar_t* APP_NAME = L"FlyMeToTheSkies";

HANDLE  hSimConnect = NULL;

SIMCONNECT_DATA_DEFINITION_ID	DATA_DEF_POSITION = 1000;
SIMCONNECT_DATA_REQUEST_ID		DATA_REQUEST_POSITION = 100;
SIMCONNECT_DATA_REQUEST_ID		REQUEST_SIM_STATE = 101;
SIMCONNECT_CLIENT_EVENT_ID		EVENT_SIM_STATE = 1;

const UINT WM_USER_SIMCONNECT = WM_USER + 1;
const UINT WM_USER_TRAY = WM_USER + 2;
const UINT TRAY_ICON_ID = 1;

const UINT_PTR TIMER_POLL = 1;
const UINT_PTR TIMER_RECONNECT = 2;
const UINT POLL_INTERVAL_MS = 1000;
const UINT RECONNECT_INTERVAL_MS = 5000;

const int IDC_STATUS = 101;
const int IDC_COORDS = 102;
const int IDC_MAPLINK = 103;
const int IDC_PORTLABEL = 105;
const int IDC_PORTEDIT = 106;
const int IDC_APPLYPORT = 107;
const int IDC_ATTITUDE = 108;
const int IDC_SPEEDS = 109;
const int IDC_TIMES = 110;
const int IDC_QUIT = 111;
const int IDC_AIRCRAFT = 112;

const UINT ID_TRAY_OPEN = 201;
const UINT ID_TRAY_EXIT = 202;

// Sent by Explorer when the taskbar is recreated; the tray icon has to be added again
const UINT WM_TASKBARCREATED = RegisterWindowMessageW(L"TaskbarCreated");

HWND g_hWnd = NULL;
HWND g_hAircraft = NULL;
HWND g_hStatus = NULL;
HWND g_hCoords = NULL;
HWND g_hAttitude = NULL;
HWND g_hSpeeds = NULL;
HWND g_hTimes = NULL;
HWND g_hMapLink = NULL;
HFONT g_hFont = NULL;
HFONT g_hBoldFont = NULL;
HFONT g_hTitleFont = NULL;
HICON g_hSmallIcon = NULL;
bool g_InTray = false;

#pragma pack(push, 1)

// Same order as the SimConnect_AddToDataDefinition calls in ConnectToSim
struct sAircraftData
{
	double latitude;
	double longitude;
	double altitude;
	double headingMagnetic;
	double headingTrue;
	double indicatedAirspeed;
	double groundSpeed;
	double onGround;
	double simulationTime;
	char title[256];		// aircraft title, UTF-8
};

#pragma pack(pop)

// Last known aircraft data, shared between the window (SimConnect) and the HTTP server
struct PositionState
{
	bool connected = false;
	bool valid = false;
	double latitude = 0.0;
	double longitude = 0.0;
	double altitude = 0.0;
	double heading = 0.0;
	double headingTrue = 0.0;
	double indicatedAirspeed = 0.0;
	double groundSpeed = 0.0;
	bool onGround = true;
	double flightTime = 0.0;
	double realTime = 0.0;
	long long timestamp = 0;
	std::string aircraft;	// UTF-8
};

// Flight time tracking, only used from the window thread
bool g_FlightTracking = false;
bool g_WasOnGround = true;
double g_TakeoffSimTime = 0.0;
double g_LastSimTime = 0.0;
ULONGLONG g_LastTickMs = 0;
double g_FlightTime = 0.0;
double g_RealTime = 0.0;

// True while a flight is loaded ("Sim" system state). In the main menu or a loading screen
// the simulator still answers the position requests, with meaningless values.
bool g_SimRunning = false;

// MSFS 2024 keeps "Sim" at 1 in the main menu, where the user's aircraft sits at latitude 0, longitude 90
bool IsMenuPosition(double latitude, double longitude)
{
	return fabs(latitude) < 1e-4 && fabs(longitude - 90.0) < 1e-3;
}

// Time airborne since the last takeoff. After landing the last values are kept until the next takeoff.
// If the app connects while already flying, it counts from that moment.
//  - g_FlightTime: simulator time, so it runs faster with simulation rate.
//  - g_RealTime: wall-clock time, not affected by simulation rate. Like g_FlightTime, it stops while paused.
void UpdateFlightTime(bool onGround, double simTime, ULONGLONG nowMs)
{
	bool restarted = false;

	// First reading, or the simulation time went back (a new flight was loaded)
	if (!g_FlightTracking || simTime < g_LastSimTime)
	{
		g_FlightTracking = true;
		restarted = true;
	}
	else if (g_WasOnGround && !onGround)
	{
		// Takeoff
		restarted = true;
	}

	if (restarted)
	{
		g_FlightTime = 0.0;
		g_RealTime = 0.0;
		g_TakeoffSimTime = simTime;
	}
	else if (!onGround && !g_WasOnGround && simTime > g_LastSimTime)
	{
		// Still airborne and the simulation is running (not paused)
		g_RealTime += (nowMs - g_LastTickMs) / 1000.0;
	}

	if (!onGround)
		g_FlightTime = simTime - g_TakeoffSimTime;

	g_WasOnGround = onGround;
	g_LastSimTime = simTime;
	g_LastTickMs = nowMs;
}

// hh:mm:ss
std::string FormatFlightTimeA(double seconds)
{
	long long total = (long long)seconds;
	char text[32] = "";
	sprintf_s(text, "%02lld:%02lld:%02lld", total / 3600, (total / 60) % 60, total % 60);
	return text;
}

std::wstring FormatFlightTime(double seconds)
{
	std::string text = FormatFlightTimeA(seconds);
	return std::wstring(text.begin(), text.end());
}

std::mutex g_StateMutex;
PositionState g_State;

PositionState GetState()
{
	std::lock_guard<std::mutex> lock(g_StateMutex);
	return g_State;
}

#pragma region Ui

void UpdateTrayTip();

// Converts decimal degrees to URL-encoded degrees, minutes and seconds:
// 19.107112 -> 19%C2%B006'25.6%22N  (19°06'25.6"N)
std::wstring ToDmsUrl(double value, wchar_t positive, wchar_t negative)
{
	wchar_t hemisphere = value >= 0 ? positive : negative;

	// Work in tenths of a second so rounding never produces 60.0"
	long long tenths = llround(fabs(value) * 36000.0);
	long long degrees = tenths / 36000;
	long long minutes = (tenths % 36000) / 600;
	long long secondsTenths = tenths % 600;

	wchar_t dms[64] = L"";
	swprintf_s(dms, L"%lld%%C2%%B0%02lld'%02lld.%lld%%22%c",
		degrees, minutes, secondsTenths / 10, secondsTenths % 10, hemisphere);
	return dms;
}

std::wstring BuildMapsUrl(double latitude, double longitude)
{
	return L"https://www.google.com/maps/place/" + ToDmsUrl(latitude, L'N', L'S') + L"+" + ToDmsUrl(longitude, L'E', L'W');
}

void UpdateUi()
{
	PositionState s = GetState();

	SetWindowTextW(g_hStatus, !s.connected ? L"Not connected" : s.valid ? L"Connected to the simulator" : L"Connected, no flight loaded");

	// Aircraft model selected in the simulator
	std::wstring aircraft = L"No aircraft";
	if (s.valid && !s.aircraft.empty())
	{
		int len = MultiByteToWideChar(CP_UTF8, 0, s.aircraft.c_str(), (int)s.aircraft.size(), NULL, 0);
		aircraft.assign(len, L'\0');
		MultiByteToWideChar(CP_UTF8, 0, s.aircraft.c_str(), (int)s.aircraft.size(), &aircraft[0], len);
	}
	wchar_t current[512] = L"";
	GetWindowTextW(g_hAircraft, current, _countof(current));
	if (aircraft != current)
		SetWindowTextW(g_hAircraft, aircraft.c_str());

	if (s.valid)
	{
		wchar_t coords[128] = L"";
		swprintf_s(coords, L"Latitude: %.6f    Longitude: %.6f", s.latitude, s.longitude);
		SetWindowTextW(g_hCoords, coords);

		wchar_t attitude[128] = L"";
		swprintf_s(attitude, L"Heading: %03.0f°    Altitude: %.0f ft", s.heading, s.altitude);
		SetWindowTextW(g_hAttitude, attitude);

		wchar_t speeds[128] = L"";
		swprintf_s(speeds, L"IAS: %.0f kt    GS: %.0f kt", s.indicatedAirspeed, s.groundSpeed);
		SetWindowTextW(g_hSpeeds, speeds);

		wchar_t times[128] = L"";
		swprintf_s(times, L"Flight time: %s    Real time: %s",
			FormatFlightTime(s.flightTime).c_str(), FormatFlightTime(s.realTime).c_str());
		SetWindowTextW(g_hTimes, times);

		SetWindowTextW(g_hMapLink, L"<a>Open in Google Maps</a>");
	}
	else
	{
		SetWindowTextW(g_hCoords, L"Latitude: -    Longitude: -");
		SetWindowTextW(g_hAttitude, L"Heading: -    Altitude: -");
		SetWindowTextW(g_hSpeeds, L"IAS: -    GS: -");
		SetWindowTextW(g_hTimes, L"Flight time: -    Real time: -");
		SetWindowTextW(g_hMapLink, L"Open in Google Maps");
	}

	// Forces WM_CTLCOLORSTATIC so the status is repainted with the new color
	InvalidateRect(g_hStatus, NULL, TRUE);

	UpdateTrayTip();
}

void OpenMaps()
{
	PositionState s = GetState();
	if (!s.valid)
		return;

	ShellExecuteW(NULL, L"open", BuildMapsUrl(s.latitude, s.longitude).c_str(), NULL, NULL, SW_SHOWNORMAL);
}

void FillTrayData(NOTIFYICONDATAW& nid)
{
	nid = {};
	nid.cbSize = sizeof(nid);
	nid.hWnd = g_hWnd;
	nid.uID = TRAY_ICON_ID;
	nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
	nid.uCallbackMessage = WM_USER_TRAY;
	nid.hIcon = g_hSmallIcon;

	PositionState s = GetState();
	if (s.valid)
		swprintf_s(nid.szTip, L"%s\n%.6f, %.6f", APP_NAME, s.latitude, s.longitude);
	else
		swprintf_s(nid.szTip, L"%s\n%s", APP_NAME, s.connected ? L"Connected, no flight loaded" : L"Not connected");
}

void UpdateTrayTip()
{
	if (!g_InTray)
		return;

	NOTIFYICONDATAW nid;
	FillTrayData(nid);
	Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void MinimizeToTray()
{
	NOTIFYICONDATAW nid;
	FillTrayData(nid);
	if (Shell_NotifyIconW(NIM_ADD, &nid))
	{
		g_InTray = true;
		ShowWindow(g_hWnd, SW_HIDE);
	}
}

void RestoreFromTray()
{
	if (g_InTray)
	{
		NOTIFYICONDATAW nid;
		FillTrayData(nid);
		Shell_NotifyIconW(NIM_DELETE, &nid);
		g_InTray = false;
	}

	ShowWindow(g_hWnd, SW_SHOW);
	ShowWindow(g_hWnd, SW_RESTORE);
	SetForegroundWindow(g_hWnd);
}

void ShowTrayMenu()
{
	HMENU hMenu = CreatePopupMenu();
	AppendMenuW(hMenu, MF_STRING, ID_TRAY_OPEN, L"Open");
	AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
	AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit");
	SetMenuDefaultItem(hMenu, ID_TRAY_OPEN, FALSE);

	POINT pt;
	GetCursorPos(&pt);
	// Required so the menu closes when clicking outside of it
	SetForegroundWindow(g_hWnd);
	TrackPopupMenu(hMenu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hWnd, NULL);
	DestroyMenu(hMenu);
}

#pragma endregion

#pragma region SimConnect

void SetDisconnected()
{
	NavData_OnDisconnected();

	if (hSimConnect != NULL)
	{
		SimConnect_Close(hSimConnect);
		hSimConnect = NULL;
	}

	{
		std::lock_guard<std::mutex> lock(g_StateMutex);
		g_State.connected = false;
		g_State.valid = false;
	}

	KillTimer(g_hWnd, TIMER_POLL);
	SetTimer(g_hWnd, TIMER_RECONNECT, RECONNECT_INTERVAL_MS, NULL);
	UpdateUi();
}

// No flight loaded: the position is not trusted, and the next flight starts a new flight time count
void SetNoFlight()
{
	g_FlightTracking = false;

	{
		std::lock_guard<std::mutex> lock(g_StateMutex);
		g_State.valid = false;
		g_State.aircraft.clear();
	}
	UpdateUi();
}

void CALLBACK MySignalProc(SIMCONNECT_RECV* pData, DWORD cbData, void* pContext)
{
	// Answers to the navigation data requests (waypoints, airways, procedures)
	if (NavData_OnSimConnectMessage(pData, cbData))
		return;

	switch (pData->dwID)
	{
	case SIMCONNECT_RECV_ID_SIMOBJECT_DATA:
	{
		SIMCONNECT_RECV_SIMOBJECT_DATA* pObjData = (SIMCONNECT_RECV_SIMOBJECT_DATA*)pData;

		if (pObjData->dwRequestID == DATA_REQUEST_POSITION)
		{
			sAircraftData* data = (sAircraftData*)&pObjData->dwData;
			if (!g_SimRunning || IsMenuPosition(data->latitude, data->longitude))
			{
				SetNoFlight();
				break;
			}

			bool onGround = data->onGround != 0.0;
			UpdateFlightTime(onGround, data->simulationTime, GetTickCount64());

			{
				std::lock_guard<std::mutex> lock(g_StateMutex);
				g_State.valid = true;
				g_State.latitude = data->latitude;
				g_State.longitude = data->longitude;
				g_State.altitude = data->altitude;
				g_State.heading = data->headingMagnetic;
				g_State.headingTrue = data->headingTrue;
				g_State.indicatedAirspeed = data->indicatedAirspeed;
				g_State.groundSpeed = data->groundSpeed;
				g_State.onGround = onGround;
				g_State.flightTime = g_FlightTime;
				g_State.realTime = g_RealTime;
				g_State.timestamp = (long long)time(nullptr);
				g_State.aircraft.assign(data->title, strnlen(data->title, sizeof(data->title)));
			}
			UpdateUi();
		}
	}
	break;

	case SIMCONNECT_RECV_ID_SYSTEM_STATE:
	{
		// Initial "Sim" state, requested on connection: 1 while a flight is loaded
		SIMCONNECT_RECV_SYSTEM_STATE* pState = (SIMCONNECT_RECV_SYSTEM_STATE*)pData;
		if (pState->dwRequestID == REQUEST_SIM_STATE)
		{
			g_SimRunning = pState->dwInteger != 0;
			if (!g_SimRunning)
				SetNoFlight();
		}
	}
	break;

	case SIMCONNECT_RECV_ID_EVENT:
	{
		// "Sim" system event: 1 = SimStart (flight loaded), 0 = SimStop (back to the menu)
		SIMCONNECT_RECV_EVENT* pEvent = (SIMCONNECT_RECV_EVENT*)pData;
		if (pEvent->uEventID == EVENT_SIM_STATE)
		{
			g_SimRunning = pEvent->dwData != 0;
			if (!g_SimRunning)
				SetNoFlight();
		}
	}
	break;

	case SIMCONNECT_RECV_ID_QUIT:
	{
		SetDisconnected();
	}
	break;

	case SIMCONNECT_RECV_ID_EXCEPTION:
	{
		SIMCONNECT_RECV_EXCEPTION* pException = (SIMCONNECT_RECV_EXCEPTION*)pData;
		pException = pException;
	}
	break;
	}
}

bool ConnectToSim()
{
	// SimConnect messages arrive at the window as WM_USER_SIMCONNECT
	HRESULT hr = SimConnect_Open(&hSimConnect, "FlyMeToTheSkies", g_hWnd, WM_USER_SIMCONNECT, 0, 0);
	if (hr != S_OK)
	{
		hSimConnect = NULL;
		return false;
	}

	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "PLANE LATITUDE", "degrees");
	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "PLANE LONGITUDE", "degrees");
	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "PLANE ALTITUDE", "feet");
	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "PLANE HEADING DEGREES MAGNETIC", "degrees");
	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "PLANE HEADING DEGREES TRUE", "degrees");
	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "AIRSPEED INDICATED", "knots");
	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "GROUND VELOCITY", "knots");
	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "SIM ON GROUND", "bool");
	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "SIMULATION TIME", "seconds");
	hr = SimConnect_AddToDataDefinition(hSimConnect, DATA_DEF_POSITION, "TITLE", NULL, SIMCONNECT_DATATYPE_STRING256);

	// Whether a flight is loaded: current state now, then SimStart / SimStop events
	g_SimRunning = false;
	hr = SimConnect_SubscribeToSystemEvent(hSimConnect, EVENT_SIM_STATE, "Sim");
	hr = SimConnect_RequestSystemState(hSimConnect, REQUEST_SIM_STATE, "Sim");

	NavData_OnConnected(hSimConnect);

	// A new connection starts a new flight time count
	g_FlightTracking = false;

	{
		std::lock_guard<std::mutex> lock(g_StateMutex);
		g_State.connected = true;
	}

	KillTimer(g_hWnd, TIMER_RECONNECT);
	SetTimer(g_hWnd, TIMER_POLL, POLL_INTERVAL_MS, NULL);
	UpdateUi();
	return true;
}

void RequestPosition()
{
	if (hSimConnect == NULL)
		return;

	HRESULT hr = SimConnect_RequestDataOnSimObject(hSimConnect, DATA_REQUEST_POSITION, DATA_DEF_POSITION, SIMCONNECT_OBJECT_ID_USER, SIMCONNECT_PERIOD_ONCE);
	if (hr != S_OK)
	{
		SetDisconnected();
	}
}

#pragma endregion

#pragma region Http

std::string BuildPositionJson()
{
	PositionState s = GetState();

	std::string flightTimeText = FormatFlightTimeA(s.flightTime);
	std::string realTimeText = FormatFlightTimeA(s.realTime);

	// Aircraft model as a JSON string (UTF-8, escaped), or null without data
	std::string aircraft = "null";
	if (s.valid && !s.aircraft.empty())
	{
		aircraft = "\"";
		for (unsigned char c : s.aircraft)
		{
			if (c == '"' || c == '\\')
			{
				aircraft += '\\';
				aircraft += (char)c;
			}
			else if (c < 0x20)
			{
				char esc[8];
				sprintf_s(esc, "\\u%04x", c);
				aircraft += esc;
			}
			else
			{
				aircraft += (char)c;
			}
		}
		aircraft += "\"";
	}

	char json[768] = "";
	sprintf_s(json,
		"\"latitude\":%.8f,\"longitude\":%.8f,"
		"\"altitude\":%.1f,\"heading\":%.1f,\"headingTrue\":%.1f,"
		"\"indicatedAirspeed\":%.1f,\"groundSpeed\":%.1f,\"onGround\":%s,"
		"\"flightTime\":%lld,\"flightTimeText\":\"%s\","
		"\"realTime\":%lld,\"realTimeText\":\"%s\",\"timestamp\":%lld}",
		s.latitude, s.longitude,
		s.altitude, s.heading, s.headingTrue,
		s.indicatedAirspeed, s.groundSpeed, s.onGround ? "true" : "false",
		(long long)s.flightTime, flightTimeText.c_str(),
		(long long)s.realTime, realTimeText.c_str(), s.timestamp);

	return std::string("{\"connected\":") + (s.connected ? "true" : "false") +
		",\"valid\":" + (s.valid ? "true" : "false") +
		",\"aircraft\":" + aircraft + "," + json;
}

void SendResponse(SOCKET client, const char* status, const char* contentType, const std::string& body)
{
	std::string response = std::string("HTTP/1.1 ") + status + "\r\n"
		"Content-Type: " + contentType + "\r\n"
		"Content-Length: " + std::to_string(body.size()) + "\r\n"
		"Access-Control-Allow-Origin: *\r\n"
		"Access-Control-Allow-Methods: GET, OPTIONS\r\n"
		"Access-Control-Allow-Headers: *\r\n"
		"Cache-Control: no-store\r\n"
		"Connection: close\r\n"
		"\r\n" + body;

	send(client, response.c_str(), (int)response.size(), 0);
}

std::atomic<int> g_ActiveClients(0);

void HandleClient(SOCKET client)
{
	char buffer[4096] = "";
	int received = recv(client, buffer, sizeof(buffer) - 1, 0);
	if (received > 0)
	{
		buffer[received] = '\0';
		std::string request(buffer);

		// First line: "METHOD /path HTTP/1.1"
		std::string firstLine = request.substr(0, request.find("\r\n"));
		size_t sp1 = firstLine.find(' ');
		size_t sp2 = firstLine.find(' ', sp1 + 1);
		std::string method = firstLine.substr(0, sp1);
		std::string path = (sp1 != std::string::npos) ? firstLine.substr(sp1 + 1, sp2 - sp1 - 1) : "";
		std::string query;
		size_t question = path.find('?');
		if (question != std::string::npos)
		{
			query = path.substr(question + 1);
			path = path.substr(0, question);
		}

		std::string navStatus, navBody;
		if (method == "OPTIONS")
		{
			SendResponse(client, "204 No Content", "text/plain", "");
		}
		else if (method == "GET" && (path == "/api/position" || path == "/api/position/"))
		{
			SendResponse(client, "200 OK", "application/json; charset=utf-8", BuildPositionJson());
		}
		else if (method == "GET" && NavData_HandleHttp(path, query, navStatus, navBody))
		{
			SendResponse(client, navStatus.c_str(), "application/json; charset=utf-8", navBody);
		}
		else
		{
			SendResponse(client, "404 Not Found", "application/json; charset=utf-8", "{\"error\":\"not found\"}");
		}
	}

	shutdown(client, SD_BOTH);
	closesocket(client);
}

void HttpServerLoop(SOCKET listenSocket)
{
	while (true)
	{
		SOCKET client = accept(listenSocket, NULL, NULL);
		if (client == INVALID_SOCKET)
		{
			// When the listening socket has been closed (StopHttp) the thread ends
			if (WSAGetLastError() == WSAECONNRESET)
				continue;
			break;
		}

		DWORD timeout = 2000;
		setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));

		// Each client on its own thread: navigation data requests can take a while
		// and must not hold up /api/position
		g_ActiveClients++;
		std::thread([client]()
		{
			HandleClient(client);
			g_ActiveClients--;
		}).detach();
	}
}

// Waits a little for clients that are still being answered (used when quitting)
void WaitForClients()
{
	for (int i = 0; i < 50 && g_ActiveClients > 0; ++i)
		Sleep(100);
}

SOCKET StartHttpServer(unsigned short port)
{
	SOCKET listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (listenSocket == INVALID_SOCKET)
		return INVALID_SOCKET;

	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons(port);

	if (bind(listenSocket, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR ||
		listen(listenSocket, SOMAXCONN) == SOCKET_ERROR)
	{
		closesocket(listenSocket);
		return INVALID_SOCKET;
	}

	return listenSocket;
}

SOCKET g_ListenSocket = INVALID_SOCKET;
std::thread g_HttpThread;
unsigned short g_ListenPort = 0;

bool StartHttp(unsigned short port)
{
	SOCKET listenSocket = StartHttpServer(port);
	if (listenSocket == INVALID_SOCKET)
		return false;

	g_ListenSocket = listenSocket;
	g_ListenPort = port;
	g_HttpThread = std::thread(HttpServerLoop, listenSocket);
	return true;
}

void StopHttp()
{
	if (g_ListenSocket == INVALID_SOCKET)
		return;

	// Closing the socket unblocks accept() and ends the HTTP thread
	closesocket(g_ListenSocket);
	g_ListenSocket = INVALID_SOCKET;
	g_ListenPort = 0;
	if (g_HttpThread.joinable())
		g_HttpThread.join();
}

#pragma endregion

#pragma region Settings

const wchar_t* REGISTRY_KEY = L"Software\\FlyMeToTheSkies";
const DWORD DEFAULT_PORT = 8080;

unsigned short LoadPort()
{
	DWORD port = DEFAULT_PORT;
	DWORD size = sizeof(port);
	if (RegGetValueW(HKEY_CURRENT_USER, REGISTRY_KEY, L"Port", RRF_RT_REG_DWORD, NULL, &port, &size) != ERROR_SUCCESS ||
		port == 0 || port > 65535)
	{
		port = DEFAULT_PORT;
	}
	return (unsigned short)port;
}

void SavePort(unsigned short port)
{
	DWORD value = port;
	RegSetKeyValueW(HKEY_CURRENT_USER, REGISTRY_KEY, L"Port", REG_DWORD, &value, sizeof(value));
}

#pragma endregion

#pragma region Window

unsigned short g_Port = 8080;
HWND g_hPortEdit = NULL;

void StartHttpOrWarn()
{
	if (!StartHttp(g_Port))
	{
		wchar_t error[128] = L"";
		swprintf_s(error, L"Could not open port %u. Another application may be using it.", g_Port);
		MessageBoxW(g_hWnd, error, APP_NAME, MB_ICONERROR);
	}
}

void ApplyPort()
{
	wchar_t text[16] = L"";
	GetWindowTextW(g_hPortEdit, text, _countof(text));
	int port = _wtoi(text);
	if (port < 1 || port > 65535)
	{
		MessageBoxW(g_hWnd, L"Enter a port between 1 and 65535.", APP_NAME, MB_ICONWARNING);
		return;
	}

	if (g_ListenSocket != INVALID_SOCKET && g_ListenPort == port)
		return;

	unsigned short previousPort = g_ListenPort;
	StopHttp();

	if (StartHttp((unsigned short)port))
	{
		g_Port = (unsigned short)port;
		SavePort(g_Port);
	}
	else
	{
		wchar_t error[160] = L"";
		swprintf_s(error, L"Could not open port %d. Another application may be using it.", port);
		MessageBoxW(g_hWnd, error, APP_NAME, MB_ICONERROR);

		// Go back to listening on the previous port
		if (previousPort != 0 && StartHttp(previousPort))
		{
			swprintf_s(text, L"%u", previousPort);
			SetWindowTextW(g_hPortEdit, text);
		}
		else
		{
			g_Port = (unsigned short)port;
		}
	}
}

HWND CreateLabel(HWND parent, int id, const wchar_t* text, int x, int y, int w, int h, HFONT font)
{
	HWND hCtrl = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT,
		x, y, w, h, parent, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
	SendMessageW(hCtrl, WM_SETFONT, (WPARAM)font, TRUE);
	return hCtrl;
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
	case WM_CREATE:
	{
		g_hWnd = hWnd;

		// The aircraft position is used to choose between waypoints with the same name
		NavData_Setup(hWnd, [](double& latitude, double& longitude)
		{
			PositionState s = GetState();
			latitude = s.latitude;
			longitude = s.longitude;
			return s.valid;
		});

		NONCLIENTMETRICSW ncm = { sizeof(ncm) };
		SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
		ncm.lfMessageFont.lfHeight = -16;
		g_hFont = CreateFontIndirectW(&ncm.lfMessageFont);
		ncm.lfMessageFont.lfWeight = FW_BOLD;
		g_hBoldFont = CreateFontIndirectW(&ncm.lfMessageFont);
		ncm.lfMessageFont.lfHeight = -24;
		g_hTitleFont = CreateFontIndirectW(&ncm.lfMessageFont);

		// Aircraft model: larger and in its own color; long names end with "..."
		g_hAircraft = CreateLabel(hWnd, IDC_AIRCRAFT, L"", 20, 16, 440, 32, g_hTitleFont);
		SetWindowLongW(g_hAircraft, GWL_STYLE, GetWindowLongW(g_hAircraft, GWL_STYLE) | SS_ENDELLIPSIS | SS_NOPREFIX);

		g_hStatus = CreateLabel(hWnd, IDC_STATUS, L"", 20, 60, 400, 24, g_hBoldFont);
		g_hCoords = CreateLabel(hWnd, IDC_COORDS, L"", 20, 96, 440, 24, g_hFont);
		g_hAttitude = CreateLabel(hWnd, IDC_ATTITUDE, L"", 20, 124, 440, 24, g_hFont);
		g_hSpeeds = CreateLabel(hWnd, IDC_SPEEDS, L"", 20, 152, 440, 24, g_hFont);
		g_hTimes = CreateLabel(hWnd, IDC_TIMES, L"", 20, 180, 440, 24, g_hFont);

		g_hMapLink = CreateWindowExW(0, WC_LINK, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
			20, 212, 400, 24, hWnd, (HMENU)(INT_PTR)IDC_MAPLINK, GetModuleHandleW(NULL), NULL);
		SendMessageW(g_hMapLink, WM_SETFONT, (WPARAM)g_hFont, TRUE);

		CreateLabel(hWnd, IDC_PORTLABEL, L"Port:", 20, 256, 60, 24, g_hFont);

		wchar_t port[16] = L"";
		swprintf_s(port, L"%u", g_Port);
		g_hPortEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", port, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
			84, 253, 80, 28, hWnd, (HMENU)(INT_PTR)IDC_PORTEDIT, GetModuleHandleW(NULL), NULL);
		SendMessageW(g_hPortEdit, WM_SETFONT, (WPARAM)g_hFont, TRUE);
		SendMessageW(g_hPortEdit, EM_SETLIMITTEXT, 5, 0);

		HWND hApply = CreateWindowExW(0, L"BUTTON", L"Apply", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
			176, 252, 100, 30, hWnd, (HMENU)(INT_PTR)IDC_APPLYPORT, GetModuleHandleW(NULL), NULL);
		SendMessageW(hApply, WM_SETFONT, (WPARAM)g_hFont, TRUE);

		HWND hQuit = CreateWindowExW(0, L"BUTTON", L"Quit", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
			360, 252, 100, 30, hWnd, (HMENU)(INT_PTR)IDC_QUIT, GetModuleHandleW(NULL), NULL);
		SendMessageW(hQuit, WM_SETFONT, (WPARAM)g_hFont, TRUE);

		UpdateUi();

		if (!ConnectToSim())
		{
			SetTimer(hWnd, TIMER_RECONNECT, RECONNECT_INTERVAL_MS, NULL);
		}
	}
	return 0;

	case WM_USER_NAVDATA:
	{
		// Navigation data request from the HTTP server
		NavData_OnJobMessage(lParam);
	}
	return 0;

	case WM_USER_SIMCONNECT:
	{
		if (hSimConnect != NULL)
		{
			SimConnect_CallDispatch(hSimConnect, MySignalProc, NULL);
		}
	}
	return 0;

	case WM_TIMER:
	{
		if (wParam == TIMER_POLL)
		{
			// Request the user's aircraft position every second
			RequestPosition();
			NavData_OnTimer();
		}
		else if (wParam == TIMER_RECONNECT)
		{
			ConnectToSim();
		}
	}
	return 0;

	case WM_COMMAND:
	{
		switch (LOWORD(wParam))
		{
		case IDC_APPLYPORT:
		case IDOK: // Enter in the port field
			ApplyPort();
			break;
		case ID_TRAY_OPEN:
			RestoreFromTray();
			break;
		case ID_TRAY_EXIT:
		case IDC_QUIT:
			DestroyWindow(hWnd);
			break;
		}
	}
	return 0;

	case WM_CLOSE:
	{
		// The title bar X sends the window to the tray; the Quit button or "Exit" in the tray icon menu quits the app
		MinimizeToTray();
	}
	return 0;

	case WM_USER_TRAY:
	{
		switch (LOWORD(lParam))
		{
		case WM_LBUTTONDBLCLK:
			RestoreFromTray();
			break;
		case WM_RBUTTONUP:
		case WM_CONTEXTMENU:
			ShowTrayMenu();
			break;
		}
	}
	return 0;

	case WM_NOTIFY:
	{
		NMHDR* pHdr = (NMHDR*)lParam;
		if (pHdr->idFrom == IDC_MAPLINK && (pHdr->code == NM_CLICK || pHdr->code == NM_RETURN))
		{
			OpenMaps();
		}
	}
	return 0;

	case WM_CTLCOLORSTATIC:
	{
		HDC hdc = (HDC)wParam;
		SetBkMode(hdc, TRANSPARENT);
		if ((HWND)lParam == g_hStatus)
		{
			SetTextColor(hdc, GetState().connected ? RGB(0, 150, 0) : RGB(200, 0, 0));
		}
		else if ((HWND)lParam == g_hAircraft)
		{
			SetTextColor(hdc, RGB(0, 84, 166));	// blue
		}
		return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
	}

	case WM_DESTROY:
	{
		KillTimer(hWnd, TIMER_POLL);
		KillTimer(hWnd, TIMER_RECONNECT);
		NavData_OnDisconnected();
		if (hSimConnect != NULL)
		{
			SimConnect_Close(hSimConnect);
			hSimConnect = NULL;
		}
		if (g_InTray)
		{
			NOTIFYICONDATAW nid;
			FillTrayData(nid);
			Shell_NotifyIconW(NIM_DELETE, &nid);
			g_InTray = false;
		}
		DeleteObject(g_hFont);
		DeleteObject(g_hBoldFont);
		DeleteObject(g_hTitleFont);
		PostQuitMessage(0);
	}
	return 0;
	}

	if (msg == WM_TASKBARCREATED && g_InTray)
	{
		NOTIFYICONDATAW nid;
		FillTrayData(nid);
		Shell_NotifyIconW(NIM_ADD, &nid);
		return 0;
	}

	return DefWindowProcW(hWnd, msg, wParam, lParam);
}

#pragma endregion

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR lpCmdLine, int nCmdShow)
{
	// Last port used; another one can be forced from the command line
	g_Port = LoadPort();
	if (lpCmdLine != NULL && lpCmdLine[0] != L'\0')
	{
		int port = _wtoi(lpCmdLine);
		if (port >= 1 && port <= 65535)
			g_Port = (unsigned short)port;
	}

	INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_LINK_CLASS };
	InitCommonControlsEx(&icc);

	WSADATA wsaData;
	if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
		return(-1);

	WNDCLASSEXW wc = { sizeof(wc) };
	wc.lpfnWndProc = WndProc;
	wc.hInstance = hInstance;
	wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
	wc.hIcon = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
		GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
	g_hSmallIcon = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
		GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
	wc.hIconSm = g_hSmallIcon;
	wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
	wc.lpszClassName = L"FlyMeToTheSkiesWindow";
	RegisterClassExW(&wc);

	RECT rc = { 0, 0, 480, 300 };
	DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
	AdjustWindowRect(&rc, style, FALSE);

	HWND hWnd = CreateWindowExW(0, wc.lpszClassName, APP_NAME, style,
		CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
		NULL, NULL, hInstance, NULL);

	ShowWindow(hWnd, nCmdShow);
	UpdateWindow(hWnd);

	StartHttpOrWarn();

	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0)
	{
		if (!IsDialogMessageW(hWnd, &msg))
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}

	StopHttp();
	WaitForClients();
	WSACleanup();
	return 0;
}
