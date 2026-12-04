#pragma once

#include <windows.h>
#include <string>
#include <functional>

#include "SimConnect.h"

/*
Navigation data read from the simulator's own database (SimConnect facilities API):

	GET /api/waypoint?ident=BOMBI[&region=ED][&type=W|V|N]
	GET /api/airway?name=UN725&ident=BOMBI[&region=ED]
	GET /api/sid?airport=LEMD[&name=XXXXX1A][&runway=36L][&transition=XXXXX]
	GET /api/star?airport=LEMD[&name=XXXXX1A][&runway=32R][&transition=XXXXX]
	GET /api/approach?airport=LEMD[&name=ILS Z 32R][&transition=XXXXX]

The HTTP thread hands each request to the window thread (which owns the SimConnect
connection) with WM_USER_NAVDATA and waits for the answer.
*/

const UINT WM_USER_NAVDATA = WM_USER + 3;

// Window thread
void NavData_Setup(HWND hWnd, std::function<bool(double&, double&)> getAircraftPosition);
void NavData_OnConnected(HANDLE hSimConnect);
void NavData_OnDisconnected();
bool NavData_OnSimConnectMessage(SIMCONNECT_RECV* pData, DWORD cbData);
void NavData_OnTimer();
void NavData_OnJobMessage(LPARAM lParam);

// HTTP thread. Returns false when the path is not a navigation data endpoint.
bool NavData_HandleHttp(const std::string& path, const std::string& query, std::string& status, std::string& body);
