#include "NavData.h"

#include <map>
#include <set>
#include <vector>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstddef>

namespace
{

const SIMCONNECT_DATA_DEFINITION_ID DEF_WAYPOINT = 2001;
const SIMCONNECT_DATA_DEFINITION_ID DEF_DEPARTURE = 2002;
const SIMCONNECT_DATA_DEFINITION_ID DEF_ARRIVAL = 2003;
const SIMCONNECT_DATA_DEFINITION_ID DEF_APPROACH = 2004;

const DWORD FIRST_REQUEST_ID = 10000;
const double METERS_TO_FEET = 3.28083989501;
const double METERS_PER_NM = 1852.0;
const size_t MAX_AIRWAY_FIXES = 1000;
const ULONGLONG TIMEOUT_MS = 15000;
const ULONGLONG AIRWAY_TIMEOUT_MS = 60000;

const char* HTTP_OK = "200 OK";
const char* HTTP_BAD_REQUEST = "400 Bad Request";
const char* HTTP_NOT_FOUND = "404 Not Found";
const char* HTTP_UNAVAILABLE = "503 Service Unavailable";
const char* HTTP_TIMEOUT = "504 Gateway Timeout";

#pragma pack(push, 1)

// Each struct follows the order of the SimConnect_AddToFacilityDefinition calls in NavData_OnConnected

struct sNavWaypoint
{
	double latitude;
	double longitude;
	double altitude;		// meters
	int type;
	float magvar;
	char icao[8];
	char region[8];
	int isTerminal;
	int nRoutes;
};

struct sNavRoute
{
	char nextIcao[8];
	char nextRegion[8];
	int nextType;
	char prevIcao[8];
	char prevRegion[8];
	int prevType;
	float nextAltitude;		// meters
	float prevAltitude;		// meters
	char name[32];
	int type;
};

struct sNavAirport
{
	double latitude;
	double longitude;
	double altitude;		// meters
	char name[32];
};

struct sNavProcedure		// DEPARTURE / ARRIVAL
{
	char name[8];
	int nRunwayTransitions;
	int nEnrouteTransitions;
	int nLegs;
};

struct sNavRunwayTransition
{
	int runwayNumber;
	int runwayDesignator;
	int nLegs;
};

struct sNavEnrouteTransition
{
	char name[8];
	int nLegs;
};

struct sNavApproach
{
	int type;
	int suffix;
	int runwayNumber;
	int runwayDesignator;
	char fafIcao[8];
	char fafRegion[8];
	int nTransitions;
	int nFinalLegs;
	int nMissedLegs;
};

struct sNavApproachTransition
{
	int type;
	char iafIcao[8];
	char iafRegion[8];
	char name[8];
	int nLegs;
};

struct sNavLeg				// APPROACH_LEG / FINAL_APPROACH_LEG / MISSED_APPROACH_LEG
{
	int type;
	char fixIcao[8];
	char fixRegion[8];
	int fixType;
	double fixLatitude;
	double fixLongitude;
	double fixAltitude;		// meters
	int flyOver;
	int distanceMinute;
	int trueDegree;
	int turnDirection;
	float course;
	float routeDistance;	// meters, or minutes when distanceMinute
	int altitudeDescription;
	float altitude1;		// meters
	float altitude2;		// meters
	float speedLimit;		// knots
	float verticalAngle;
	int isIaf;
	int isIf;
	int isFaf;
	int isMap;
};

#pragma pack(pop)

#pragma region Helpers

std::string Fixed(const char* text, size_t size)
{
	return std::string(text, strnlen(text, size));
}

#define FIXED(field) Fixed(field, sizeof(field))

std::string Upper(std::string text)
{
	for (char& c : text)
		c = (char)toupper((unsigned char)c);
	return text;
}

std::string Trim(const std::string& text)
{
	size_t first = text.find_first_not_of(" \t");
	if (first == std::string::npos)
		return "";
	size_t last = text.find_last_not_of(" \t");
	return text.substr(first, last - first + 1);
}

// Upper case without spaces, dashes or "RWY", so "ILS Z RWY 32R" matches "ILS Z 32R"
std::string NormalizeName(const std::string& text)
{
	std::string out;
	for (char c : Upper(text))
	{
		if (c != ' ' && c != '-' && c != '_' && c != '(' && c != ')')
			out += c;
	}
	size_t pos;
	while ((pos = out.find("RWY")) != std::string::npos)
		out.erase(pos, 3);
	return out;
}

std::string NormalizeRunway(const std::string& text)
{
	std::string runway = NormalizeName(text);
	if (runway.compare(0, 2, "RW") == 0)
		runway.erase(0, 2);
	if (!runway.empty() && isdigit((unsigned char)runway[0]) && (runway.size() == 1 || !isdigit((unsigned char)runway[1])))
		runway = "0" + runway;
	return runway;
}

std::string JStr(const std::string& text)
{
	std::string out = "\"";
	for (unsigned char c : text)
	{
		switch (c)
		{
		case '"': out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (c < 0x20)
			{
				char buf[8];
				sprintf_s(buf, "\\u%04x", c);
				out += buf;
			}
			else
			{
				out += (char)c;
			}
		}
	}
	return out + "\"";
}

std::string JNum(double value, int decimals)
{
	if (!std::isfinite(value))
		return "null";
	char buf[64];
	sprintf_s(buf, "%.*f", decimals, value);
	return buf;
}

std::string JBool(bool value)
{
	return value ? "true" : "false";
}

std::string JArray(const std::vector<std::string>& items)
{
	std::string out = "[";
	for (size_t i = 0; i < items.size(); ++i)
	{
		if (i > 0)
			out += ",";
		out += items[i];
	}
	return out + "]";
}

std::string JStrArray(const std::vector<std::string>& items)
{
	std::vector<std::string> quoted;
	for (const std::string& item : items)
		quoted.push_back(JStr(item));
	return JArray(quoted);
}

std::string ErrorJson(const std::string& message, const std::string& extra = "")
{
	return "{\"error\":" + JStr(message) + extra + "}";
}

// 'W', 'V', 'N', 'A' stored as an int
std::string IcaoTypeText(int type)
{
	if (type >= 'A' && type <= 'Z')
		return std::string(1, (char)type);
	return "";
}

std::string RunwayName(int number, int designator)
{
	static const char* compass[] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
	static const char* designators[] = { "", "L", "R", "C", "W", "A", "B" };

	std::string name;
	if (number >= 1 && number <= 36)
	{
		char buf[8];
		sprintf_s(buf, "%02d", number);
		name = buf;
	}
	else if (number >= 37 && number <= 44)
	{
		name = compass[number - 37];
	}
	else
	{
		return "";
	}

	if (designator >= 1 && designator <= 6)
		name += designators[designator];
	return name;
}

const char* LegTypeName(int type)
{
	static const char* names[] = { "UNKNOWN", "AF", "CA", "CD", "CF", "CI", "CR", "DF", "FA", "FC", "FD", "FM",
		"HA", "HF", "HM", "IF", "PI", "RF", "TF", "VA", "VD", "VI", "VM", "VR" };
	return (type >= 0 && type < (int)_countof(names)) ? names[type] : "UNKNOWN";
}

const char* AltitudeDescriptionName(int value)
{
	static const char* names[] = { "NONE", "AT", "AT_OR_ABOVE", "AT_OR_BELOW", "BETWEEN" };
	return (value >= 0 && value < (int)_countof(names)) ? names[value] : "NONE";
}

const char* TurnName(int value)
{
	static const char* names[] = { "NONE", "LEFT", "RIGHT", "EITHER" };
	return (value >= 0 && value < (int)_countof(names)) ? names[value] : "NONE";
}

std::string ApproachTypeName(int type)
{
	static const char* names[] = { "UNDEFINED", "GPS", "VOR", "NDB", "ILS", "LOC", "SDF", "LDA", "VORDME", "NDBDME", "RNAV", "LOC BC" };
	if (type >= 0 && type < (int)_countof(names))
		return names[type];
	return "TYPE" + std::to_string(type);
}

const char* WaypointTypeName(int type)
{
	static const char* names[] = { "NONE", "NAMED", "UNNAMED", "VOR", "NDB", "OFFROUTE", "IAF", "FAF", "RNAV", "VFR" };
	return (type >= 0 && type < (int)_countof(names)) ? names[type] : "NONE";
}

const char* RouteTypeName(int type)
{
	static const char* names[] = { "NONE", "VICTOR", "JET", "BOTH" };
	return (type >= 0 && type < (int)_countof(names)) ? names[type] : "NONE";
}

// Type of the waypoint as an ICAO type letter, as used by the type= parameter
std::string WaypointIcaoType(const sNavWaypoint& w)
{
	if (w.type == 3) return "V";
	if (w.type == 4) return "N";
	return "W";
}

std::string FeetOrNull(double meters)
{
	return meters > 0.0 ? JNum(meters * METERS_TO_FEET, 0) : "null";
}

double DistanceNm(double lat1, double lon1, double lat2, double lon2)
{
	const double rad = 3.14159265358979323846 / 180.0;
	double dLat = (lat2 - lat1) * rad;
	double dLon = (lon2 - lon1) * rad;
	double a = sin(dLat / 2) * sin(dLat / 2) + cos(lat1 * rad) * cos(lat2 * rad) * sin(dLon / 2) * sin(dLon / 2);
	return 2.0 * atan2(sqrt(a), sqrt(1.0 - a)) * 3440.065;
}

#pragma endregion

#pragma region Jobs

enum class Kind { Waypoint, Airway, Departure, Arrival, Approach };

struct Node
{
	DWORD id;
	DWORD parent;
	DWORD type;
	std::vector<char> data;

	template <typename T>
	bool Get(T& out) const
	{
		if (data.size() < sizeof(T))
			return false;
		memcpy(&out, data.data(), sizeof(T));
		return true;
	}
};

struct AirwayFix
{
	sNavWaypoint waypoint;
	sNavRoute route;
};

struct Job
{
	Kind kind = Kind::Waypoint;
	std::string ident;
	std::string region;
	char icaoType = 0;
	std::string airport;
	std::string name;
	std::string runway;
	std::string transition;
	ULONGLONG timeoutMs = TIMEOUT_MS;

	// Result, read by the HTTP thread
	std::mutex mutex;
	std::condition_variable cv;
	bool done = false;
	std::string status;
	std::string body;

	// Window thread state
	ULONGLONG deadline = 0;
	DWORD requestId = 0;
	DWORD sendId = 0;
	std::vector<Node> nodes;
	std::vector<SIMCONNECT_FACILITY_MINIMAL> candidates;
	bool resolvedConflict = false;
	std::string alternatives;

	// Airway walk: 0 = start fix, 1 = following NEXT, 2 = following PREV
	int airwayPhase = 0;
	AirwayFix start = {};
	std::vector<AirwayFix> forward;
	std::vector<AirwayFix> backward;
	std::set<std::string> visited;
	std::string lastIdent;
	std::string pendingIdent;
	std::string pendingRegion;
	char pendingType = 0;
};

typedef std::shared_ptr<Job> JobPtr;

HWND g_hWnd = NULL;
HANDLE g_hSim = NULL;
std::function<bool(double&, double&)> g_GetAircraftPosition;
std::atomic<bool> g_Connected(false);

DWORD g_NextRequestId = FIRST_REQUEST_ID;
std::vector<JobPtr> g_Jobs;
std::map<DWORD, JobPtr> g_JobsByRequest;
std::map<DWORD, JobPtr> g_JobsBySendId;
std::map<DWORD, std::string> g_DefinitionSendIds;
std::vector<std::string> g_DefinitionErrors;

void Finish(const JobPtr& job, const char* status, const std::string& body)
{
	g_JobsByRequest.erase(job->requestId);
	g_JobsBySendId.erase(job->sendId);
	g_Jobs.erase(std::remove(g_Jobs.begin(), g_Jobs.end(), job), g_Jobs.end());

	std::lock_guard<std::mutex> lock(job->mutex);
	if (job->done)
		return;
	job->status = status;
	job->body = body;
	job->done = true;
	job->cv.notify_all();
}

void FinishError(const JobPtr& job, const char* status, const std::string& message, const std::string& extra = "")
{
	std::string more = extra;
	if (!g_DefinitionErrors.empty())
		more += ",\"definitionErrors\":" + JStrArray(g_DefinitionErrors);
	Finish(job, status, ErrorJson(message, more));
}

bool Issue(const JobPtr& job, SIMCONNECT_DATA_DEFINITION_ID def, const std::string& ident, const std::string& region, char type)
{
	g_JobsByRequest.erase(job->requestId);
	g_JobsBySendId.erase(job->sendId);

	job->requestId = g_NextRequestId++;
	job->nodes.clear();
	job->candidates.clear();

	HRESULT hr;
	if (type != 0)
		hr = SimConnect_RequestFacilityData_EX1(g_hSim, def, job->requestId, ident.c_str(), region.c_str(), type);
	else
		hr = SimConnect_RequestFacilityData(g_hSim, def, job->requestId, ident.c_str(), region.c_str());

	if (hr != S_OK)
	{
		FinishError(job, HTTP_UNAVAILABLE, "The request could not be sent to the simulator");
		return false;
	}

	job->sendId = 0;
	if (SimConnect_GetLastSentPacketID(g_hSim, &job->sendId) == S_OK)
		g_JobsBySendId[job->sendId] = job;
	g_JobsByRequest[job->requestId] = job;
	return true;
}

void Start(const JobPtr& job)
{
	switch (job->kind)
	{
	case Kind::Waypoint:
	case Kind::Airway:
		Issue(job, DEF_WAYPOINT, job->ident, job->region, job->icaoType);
		break;
	case Kind::Departure:
		Issue(job, DEF_DEPARTURE, job->airport, "", 0);
		break;
	case Kind::Arrival:
		Issue(job, DEF_ARRIVAL, job->airport, "", 0);
		break;
	case Kind::Approach:
		Issue(job, DEF_APPROACH, job->airport, "", 0);
		break;
	}
}

const Node* FindFirst(const Job& job, DWORD type)
{
	for (const Node& node : job.nodes)
	{
		if (node.type == type)
			return &node;
	}
	return nullptr;
}

std::vector<const Node*> Children(const Job& job, DWORD parent, DWORD type)
{
	std::vector<const Node*> out;
	for (const Node& node : job.nodes)
	{
		if (node.parent == parent && node.type == type)
			out.push_back(&node);
	}
	return out;
}

#pragma endregion

#pragma region Waypoint and airway

std::string NeighbourJson(const char* icao, size_t icaoSize, const char* region, size_t regionSize, int type)
{
	std::string ident = Fixed(icao, icaoSize);
	if (ident.empty())
		return "null";
	return "{\"ident\":" + JStr(ident) + ",\"region\":" + JStr(Fixed(region, regionSize)) + ",\"icaoType\":" + JStr(IcaoTypeText(type)) + "}";
}

void BuildWaypoint(const JobPtr& job)
{
	const Node* node = FindFirst(*job, SIMCONNECT_FACILITY_DATA_WAYPOINT);
	sNavWaypoint w;
	if (!node || !node->Get(w))
	{
		FinishError(job, HTTP_NOT_FOUND, "Waypoint " + job->ident + " not found");
		return;
	}

	std::vector<std::string> airways;
	for (const Node* routeNode : Children(*job, node->id, SIMCONNECT_FACILITY_DATA_ROUTE))
	{
		sNavRoute r;
		if (!routeNode->Get(r))
			continue;

		airways.push_back("{\"name\":" + JStr(FIXED(r.name)) +
			",\"type\":" + JStr(RouteTypeName(r.type)) +
			",\"previous\":" + NeighbourJson(r.prevIcao, sizeof(r.prevIcao), r.prevRegion, sizeof(r.prevRegion), r.prevType) +
			",\"next\":" + NeighbourJson(r.nextIcao, sizeof(r.nextIcao), r.nextRegion, sizeof(r.nextRegion), r.nextType) +
			",\"minAltitudeFromPrevious\":" + FeetOrNull(r.prevAltitude) +
			",\"minAltitudeToNext\":" + FeetOrNull(r.nextAltitude) + "}");
	}

	std::string json = "{\"ident\":" + JStr(FIXED(w.icao)) +
		",\"region\":" + JStr(FIXED(w.region)) +
		",\"icaoType\":" + JStr(WaypointIcaoType(w)) +
		",\"type\":" + JStr(WaypointTypeName(w.type)) +
		",\"latitude\":" + JNum(w.latitude, 8) +
		",\"longitude\":" + JNum(w.longitude, 8) +
		",\"altitude\":" + JNum(w.altitude * METERS_TO_FEET, 0) +
		",\"magvar\":" + JNum(w.magvar, 1) +
		",\"terminal\":" + JBool(w.isTerminal != 0) +
		",\"airways\":" + JArray(airways);
	if (!job->alternatives.empty())
		json += ",\"alternatives\":" + job->alternatives;
	json += "}";

	Finish(job, HTTP_OK, json);
}

std::string FixKey(const std::string& ident, const std::string& region, char type)
{
	return std::string(1, type) + "|" + ident + "|" + region;
}

// Route of the airway at the waypoint just received. When the airway passes the fix more than once,
// prefers the entry that links back to the fix we came from.
bool FindAirwayRoute(const Job& job, const Node* waypointNode, bool following_next, sNavRoute& out)
{
	bool found = false;
	for (const Node* routeNode : Children(job, waypointNode->id, SIMCONNECT_FACILITY_DATA_ROUTE))
	{
		sNavRoute r;
		if (!routeNode->Get(r) || Upper(FIXED(r.name)) != job.name)
			continue;

		std::string back = following_next ? FIXED(r.prevIcao) : FIXED(r.nextIcao);
		if (!found || back == job.lastIdent)
		{
			out = r;
			found = true;
			if (back == job.lastIdent)
				break;
		}
	}
	return found;
}

std::string AirwayFixJson(const AirwayFix& f)
{
	return "{\"ident\":" + JStr(FIXED(f.waypoint.icao)) +
		",\"region\":" + JStr(FIXED(f.waypoint.region)) +
		",\"icaoType\":" + JStr(WaypointIcaoType(f.waypoint)) +
		",\"type\":" + JStr(WaypointTypeName(f.waypoint.type)) +
		",\"latitude\":" + JNum(f.waypoint.latitude, 8) +
		",\"longitude\":" + JNum(f.waypoint.longitude, 8) +
		",\"minAltitudeToNext\":" + (FIXED(f.route.nextIcao).empty() ? std::string("null") : FeetOrNull(f.route.nextAltitude)) + "}";
}

void BuildAirway(const JobPtr& job)
{
	std::vector<std::string> fixes;
	for (auto it = job->backward.rbegin(); it != job->backward.rend(); ++it)
		fixes.push_back(AirwayFixJson(*it));
	fixes.push_back(AirwayFixJson(job->start));
	for (const AirwayFix& f : job->forward)
		fixes.push_back(AirwayFixJson(f));

	std::string json = "{\"name\":" + JStr(FIXED(job->start.route.name)) +
		",\"type\":" + JStr(RouteTypeName(job->start.route.type)) +
		",\"fromIdent\":" + JStr(FIXED(job->start.waypoint.icao)) +
		",\"count\":" + std::to_string(fixes.size()) +
		",\"waypoints\":" + JArray(fixes);
	if (!job->alternatives.empty())
		json += ",\"alternatives\":" + job->alternatives;
	json += "}";

	Finish(job, HTTP_OK, json);
}

// Requests the next fix of the airway walk, or builds the answer when both directions are done
void ContinueAirway(const JobPtr& job)
{
	while (true)
	{
		if (!job->pendingIdent.empty())
		{
			std::string key = FixKey(job->pendingIdent, job->pendingRegion, job->pendingType);
			size_t count = 1 + job->forward.size() + job->backward.size();
			if (job->visited.count(key) == 0 && count < MAX_AIRWAY_FIXES)
			{
				job->visited.insert(key);
				std::string ident = job->pendingIdent;
				job->pendingIdent.clear();
				Issue(job, DEF_WAYPOINT, ident, job->pendingRegion, job->pendingType);
				return;
			}
		}

		if (job->airwayPhase == 1)
		{
			// End of the NEXT direction; now walk backwards from the start fix
			job->airwayPhase = 2;
			job->lastIdent = FIXED(job->start.waypoint.icao);
			job->pendingIdent = FIXED(job->start.route.prevIcao);
			job->pendingRegion = FIXED(job->start.route.prevRegion);
			job->pendingType = (char)job->start.route.prevType;
			continue;
		}

		BuildAirway(job);
		return;
	}
}

void OnAirwayData(const JobPtr& job, bool gotData)
{
	const Node* node = gotData ? FindFirst(*job, SIMCONNECT_FACILITY_DATA_WAYPOINT) : nullptr;
	sNavWaypoint w = {};
	bool haveWaypoint = node && node->Get(w);

	if (job->airwayPhase == 0)
	{
		if (!haveWaypoint)
		{
			FinishError(job, HTTP_NOT_FOUND, "Waypoint " + job->ident + " not found");
			return;
		}

		sNavRoute r;
		if (!FindAirwayRoute(*job, node, true, r))
		{
			std::vector<std::string> names;
			for (const Node* routeNode : Children(*job, node->id, SIMCONNECT_FACILITY_DATA_ROUTE))
			{
				sNavRoute other;
				if (routeNode->Get(other) && std::find(names.begin(), names.end(), FIXED(other.name)) == names.end())
					names.push_back(FIXED(other.name));
			}
			FinishError(job, HTTP_NOT_FOUND, "Waypoint " + job->ident + " is not on airway " + job->name,
				",\"airwaysAtWaypoint\":" + JStrArray(names));
			return;
		}

		job->start = { w, r };
		job->visited.insert(FixKey(FIXED(w.icao), FIXED(w.region), WaypointIcaoType(w)[0]));
		job->airwayPhase = 1;
		job->lastIdent = FIXED(w.icao);
		job->pendingIdent = FIXED(r.nextIcao);
		job->pendingRegion = FIXED(r.nextRegion);
		job->pendingType = (char)r.nextType;
		ContinueAirway(job);
		return;
	}

	bool followingNext = job->airwayPhase == 1;
	sNavRoute r;
	if (haveWaypoint && FindAirwayRoute(*job, node, followingNext, r))
	{
		(followingNext ? job->forward : job->backward).push_back({ w, r });
		job->lastIdent = FIXED(w.icao);
		job->pendingIdent = followingNext ? FIXED(r.nextIcao) : FIXED(r.prevIcao);
		job->pendingRegion = followingNext ? FIXED(r.nextRegion) : FIXED(r.prevRegion);
		job->pendingType = (char)(followingNext ? r.nextType : r.prevType);
	}
	else
	{
		job->pendingIdent.clear();
	}
	ContinueAirway(job);
}

#pragma endregion

#pragma region Procedures

std::string LegJson(const sNavLeg& l)
{
	std::string ident = FIXED(l.fixIcao);
	bool hasFix = !ident.empty();
	int desc = l.altitudeDescription;

	return "{\"ident\":" + JStr(ident) +
		",\"region\":" + JStr(FIXED(l.fixRegion)) +
		",\"icaoType\":" + JStr(IcaoTypeText(l.fixType)) +
		",\"latitude\":" + (hasFix ? JNum(l.fixLatitude, 8) : "null") +
		",\"longitude\":" + (hasFix ? JNum(l.fixLongitude, 8) : "null") +
		",\"leg\":" + JStr(LegTypeName(l.type)) +
		",\"altitudeConstraint\":" + JStr(AltitudeDescriptionName(desc)) +
		",\"altitude1\":" + (desc >= 1 && desc <= 4 ? JNum(l.altitude1 * METERS_TO_FEET, 0) : "null") +
		",\"altitude2\":" + (desc == 4 ? JNum(l.altitude2 * METERS_TO_FEET, 0) : "null") +
		",\"speedLimit\":" + (l.speedLimit > 0.0f ? JNum(l.speedLimit, 0) : "null") +
		",\"course\":" + JNum(l.course, 1) +
		",\"courseIsTrue\":" + JBool(l.trueDegree != 0) +
		",\"distance\":" + JNum(l.distanceMinute ? l.routeDistance : l.routeDistance / METERS_PER_NM, 1) +
		",\"distanceUnit\":" + (l.distanceMinute ? "\"min\"" : "\"nm\"") +
		",\"turn\":" + JStr(TurnName(l.turnDirection)) +
		",\"flyOver\":" + JBool(l.flyOver != 0) +
		",\"verticalAngle\":" + (l.verticalAngle != 0.0f ? JNum(l.verticalAngle, 2) : "null") +
		",\"iaf\":" + JBool(l.isIaf != 0) +
		",\"if\":" + JBool(l.isIf != 0) +
		",\"faf\":" + JBool(l.isFaf != 0) +
		",\"map\":" + JBool(l.isMap != 0) + "}";
}

struct LegList
{
	std::vector<sNavLeg> legs;

	std::string Json() const
	{
		std::vector<std::string> items;
		for (const sNavLeg& l : legs)
			items.push_back(LegJson(l));
		return JArray(items);
	}
};

LegList ReadLegs(const Job& job, DWORD parent, DWORD type)
{
	LegList list;
	for (const Node* node : Children(job, parent, type))
	{
		sNavLeg l;
		if (node->Get(l))
			list.legs.push_back(l);
	}
	return list;
}

// Joins route parts, dropping a fix repeated where one part ends and the next begins
void AppendLegs(std::vector<sNavLeg>& out, const LegList& part)
{
	for (size_t i = 0; i < part.legs.size(); ++i)
	{
		const sNavLeg& l = part.legs[i];
		if (i == 0 && !out.empty())
		{
			std::string last = FIXED(out.back().fixIcao);
			if (!last.empty() && last == FIXED(l.fixIcao))
				continue;
		}
		out.push_back(l);
	}
}

std::string CombinedJson(const std::vector<sNavLeg>& legs)
{
	LegList list;
	list.legs = legs;
	return list.Json();
}

bool AirportNode(const JobPtr& job, const Node*& node, sNavAirport& airport)
{
	node = FindFirst(*job, SIMCONNECT_FACILITY_DATA_AIRPORT);
	if (!node || !node->Get(airport))
	{
		FinishError(job, HTTP_NOT_FOUND, "Airport " + job->airport + " not found");
		return false;
	}
	return true;
}

std::string AirportFields(const Job& job, const sNavAirport& a)
{
	return "\"airport\":" + JStr(job.airport) +
		",\"airportName\":" + JStr(FIXED(a.name)) +
		",\"airportLatitude\":" + JNum(a.latitude, 8) +
		",\"airportLongitude\":" + JNum(a.longitude, 8);
}

struct Transition
{
	std::string name;
	std::string extra;	// additional JSON fields
	LegList legs;
};

void BuildProcedure(const JobPtr& job, bool departure)
{
	const char* kindName = departure ? "SID" : "STAR";
	const Node* airportNode;
	sNavAirport airport;
	if (!AirportNode(job, airportNode, airport))
		return;

	DWORD procType = departure ? SIMCONNECT_FACILITY_DATA_DEPARTURE : SIMCONNECT_FACILITY_DATA_ARRIVAL;
	std::vector<const Node*> procs = Children(*job, airportNode->id, procType);

	// Runway and en route transitions of one procedure
	auto readTransitions = [&](const Node* proc, std::vector<Transition>& runways, std::vector<Transition>& enroutes)
	{
		for (const Node* node : Children(*job, proc->id, SIMCONNECT_FACILITY_DATA_RUNWAY_TRANSITION))
		{
			sNavRunwayTransition t;
			if (!node->Get(t))
				continue;
			std::string runway = RunwayName(t.runwayNumber, t.runwayDesignator);
			runways.push_back({ runway.empty() ? "ALL" : runway, "", ReadLegs(*job, node->id, SIMCONNECT_FACILITY_DATA_APPROACH_LEG) });
		}
		for (const Node* node : Children(*job, proc->id, SIMCONNECT_FACILITY_DATA_ENROUTE_TRANSITION))
		{
			sNavEnrouteTransition t;
			if (!node->Get(t))
				continue;
			enroutes.push_back({ FIXED(t.name), "", ReadLegs(*job, node->id, SIMCONNECT_FACILITY_DATA_APPROACH_LEG) });
		}
	};

	auto names = [](const std::vector<Transition>& list)
	{
		std::vector<std::string> out;
		for (const Transition& t : list)
			out.push_back(t.name);
		return out;
	};

	std::vector<std::string> available;
	for (const Node* proc : procs)
	{
		sNavProcedure p;
		if (proc->Get(p))
			available.push_back(FIXED(p.name));
	}

	// Without a name: list of the procedures of the airport
	if (job->name.empty())
	{
		std::vector<std::string> items;
		for (const Node* proc : procs)
		{
			sNavProcedure p;
			if (!proc->Get(p))
				continue;
			std::vector<Transition> runways, enroutes;
			readTransitions(proc, runways, enroutes);
			items.push_back("{\"name\":" + JStr(FIXED(p.name)) +
				",\"runways\":" + JStrArray(names(runways)) +
				",\"transitions\":" + JStrArray(names(enroutes)) + "}");
		}
		Finish(job, HTTP_OK, "{" + AirportFields(*job, airport) + ",\"type\":\"" + kindName + "\",\"procedures\":" + JArray(items) + "}");
		return;
	}

	const Node* selected = nullptr;
	sNavProcedure proc = {};
	for (const Node* node : procs)
	{
		sNavProcedure p;
		if (node->Get(p) && Upper(FIXED(p.name)) == job->name)
		{
			selected = node;
			proc = p;
			break;
		}
	}
	if (!selected)
	{
		FinishError(job, HTTP_NOT_FOUND, std::string(kindName) + " " + job->name + " not found at " + job->airport,
			",\"available\":" + JStrArray(available));
		return;
	}

	std::vector<Transition> runways, enroutes;
	readTransitions(selected, runways, enroutes);
	LegList common = ReadLegs(*job, selected->id, SIMCONNECT_FACILITY_DATA_APPROACH_LEG);

	// Optional filters
	if (!job->runway.empty())
	{
		std::vector<Transition> filtered;
		for (const Transition& t : runways)
		{
			if (t.name == "ALL" || NormalizeRunway(t.name) == NormalizeRunway(job->runway))
				filtered.push_back(t);
		}
		if (filtered.empty() && !runways.empty())
		{
			FinishError(job, HTTP_NOT_FOUND, "Runway " + job->runway + " not found in " + kindName + " " + job->name,
				",\"runways\":" + JStrArray(names(runways)));
			return;
		}
		runways = filtered;
	}
	if (!job->transition.empty())
	{
		std::vector<Transition> filtered;
		for (const Transition& t : enroutes)
		{
			if (Upper(t.name) == job->transition)
				filtered.push_back(t);
		}
		if (filtered.empty())
		{
			FinishError(job, HTTP_NOT_FOUND, "Transition " + job->transition + " not found in " + kindName + " " + job->name,
				",\"transitions\":" + JStrArray(names(enroutes)));
			return;
		}
		enroutes = filtered;
	}

	auto transitionsJson = [](const std::vector<Transition>& list, const char* key)
	{
		std::vector<std::string> items;
		for (const Transition& t : list)
			items.push_back(std::string("{\"") + key + "\":" + JStr(t.name) + ",\"waypoints\":" + t.legs.Json() + "}");
		return JArray(items);
	};

	// Full route, only with the transitions that are uniquely selected
	std::vector<sNavLeg> combined;
	const LegList* runwayPart = runways.size() == 1 ? &runways[0].legs : nullptr;
	const LegList* enroutePart = enroutes.size() == 1 ? &enroutes[0].legs : nullptr;
	if (departure)
	{
		if (runwayPart) AppendLegs(combined, *runwayPart);
		AppendLegs(combined, common);
		if (enroutePart) AppendLegs(combined, *enroutePart);
	}
	else
	{
		if (enroutePart) AppendLegs(combined, *enroutePart);
		AppendLegs(combined, common);
		if (runwayPart) AppendLegs(combined, *runwayPart);
	}

	std::string json = "{" + AirportFields(*job, airport) +
		",\"type\":\"" + kindName + "\"" +
		",\"name\":" + JStr(FIXED(proc.name)) +
		",\"runway\":" + (runwayPart ? JStr(runways[0].name) : "null") +
		",\"transition\":" + (enroutePart ? JStr(enroutes[0].name) : "null") +
		",\"waypoints\":" + CombinedJson(combined) +
		",\"runwayTransitions\":" + transitionsJson(runways, "runway") +
		",\"commonWaypoints\":" + common.Json() +
		",\"enrouteTransitions\":" + transitionsJson(enroutes, "name") + "}";

	Finish(job, HTTP_OK, json);
}

std::string ApproachName(const sNavApproach& a)
{
	std::string name = ApproachTypeName(a.type);
	std::string runway = RunwayName(a.runwayNumber, a.runwayDesignator);
	char suffix = (a.suffix >= 'A' && a.suffix <= 'Z') ? (char)a.suffix : 0;

	if (runway.empty())
		return suffix ? name + "-" + suffix : name;
	if (suffix)
		name += std::string(" ") + suffix;
	return name + " " + runway;
}

void BuildApproach(const JobPtr& job)
{
	const Node* airportNode;
	sNavAirport airport;
	if (!AirportNode(job, airportNode, airport))
		return;

	std::vector<const Node*> procs = Children(*job, airportNode->id, SIMCONNECT_FACILITY_DATA_APPROACH);

	auto readTransitions = [&](const Node* proc)
	{
		std::vector<Transition> list;
		for (const Node* node : Children(*job, proc->id, SIMCONNECT_FACILITY_DATA_APPROACH_TRANSITION))
		{
			sNavApproachTransition t;
			if (!node->Get(t))
				continue;
			std::string name = FIXED(t.name);
			if (name.empty())
				name = FIXED(t.iafIcao);
			list.push_back({ name, ",\"iaf\":" + JStr(FIXED(t.iafIcao)),
				ReadLegs(*job, node->id, SIMCONNECT_FACILITY_DATA_APPROACH_LEG) });
		}
		return list;
	};

	auto names = [](const std::vector<Transition>& list)
	{
		std::vector<std::string> out;
		for (const Transition& t : list)
			out.push_back(t.name);
		return out;
	};

	std::vector<std::string> available;
	for (const Node* node : procs)
	{
		sNavApproach a;
		if (node->Get(a))
			available.push_back(ApproachName(a));
	}

	auto header = [](const sNavApproach& a)
	{
		char suffix[2] = { (a.suffix >= 'A' && a.suffix <= 'Z') ? (char)a.suffix : '\0', '\0' };
		return "\"name\":" + JStr(ApproachName(a)) +
			",\"approachType\":" + JStr(ApproachTypeName(a.type)) +
			",\"runway\":" + JStr(RunwayName(a.runwayNumber, a.runwayDesignator)) +
			",\"suffix\":" + JStr(suffix);
	};

	if (job->name.empty())
	{
		std::vector<std::string> items;
		for (const Node* node : procs)
		{
			sNavApproach a;
			if (!node->Get(a))
				continue;
			items.push_back("{" + header(a) + ",\"transitions\":" + JStrArray(names(readTransitions(node))) + "}");
		}
		Finish(job, HTTP_OK, "{" + AirportFields(*job, airport) + ",\"type\":\"APPROACH\",\"procedures\":" + JArray(items) + "}");
		return;
	}

	const Node* selected = nullptr;
	sNavApproach approach = {};
	for (const Node* node : procs)
	{
		sNavApproach a;
		if (node->Get(a) && NormalizeName(ApproachName(a)) == NormalizeName(job->name))
		{
			selected = node;
			approach = a;
			break;
		}
	}
	if (!selected)
	{
		FinishError(job, HTTP_NOT_FOUND, "Approach " + job->name + " not found at " + job->airport,
			",\"available\":" + JStrArray(available));
		return;
	}

	std::vector<Transition> transitions = readTransitions(selected);
	if (!job->transition.empty())
	{
		std::vector<Transition> filtered;
		for (const Transition& t : transitions)
		{
			if (Upper(t.name) == job->transition)
				filtered.push_back(t);
		}
		if (filtered.empty())
		{
			FinishError(job, HTTP_NOT_FOUND, "Transition " + job->transition + " not found in approach " + job->name,
				",\"transitions\":" + JStrArray(names(transitions)));
			return;
		}
		transitions = filtered;
	}

	LegList finalLegs = ReadLegs(*job, selected->id, SIMCONNECT_FACILITY_DATA_FINAL_APPROACH_LEG);
	LegList missedLegs = ReadLegs(*job, selected->id, SIMCONNECT_FACILITY_DATA_MISSED_APPROACH_LEG);

	const LegList* transitionPart = transitions.size() == 1 ? &transitions[0].legs : nullptr;
	std::vector<sNavLeg> combined;
	if (transitionPart)
		AppendLegs(combined, *transitionPart);
	AppendLegs(combined, finalLegs);

	std::vector<std::string> transitionItems;
	for (const Transition& t : transitions)
		transitionItems.push_back("{\"name\":" + JStr(t.name) + t.extra + ",\"waypoints\":" + t.legs.Json() + "}");

	std::string json = "{" + AirportFields(*job, airport) +
		",\"type\":\"APPROACH\"," + header(approach) +
		",\"faf\":" + JStr(FIXED(approach.fafIcao)) +
		",\"transition\":" + (transitionPart ? JStr(transitions[0].name) : "null") +
		",\"waypoints\":" + CombinedJson(combined) +
		",\"transitions\":" + JArray(transitionItems) +
		",\"finalWaypoints\":" + finalLegs.Json() +
		",\"missedApproachWaypoints\":" + missedLegs.Json() + "}";

	Finish(job, HTTP_OK, json);
}

#pragma endregion

// All the data of the current request has arrived (or the simulator said it failed)
void OnRequestDone(const JobPtr& job, bool gotData)
{
	switch (job->kind)
	{
	case Kind::Waypoint:
		BuildWaypoint(job);
		break;
	case Kind::Airway:
		OnAirwayData(job, gotData);
		break;
	case Kind::Departure:
		BuildProcedure(job, true);
		break;
	case Kind::Arrival:
		BuildProcedure(job, false);
		break;
	case Kind::Approach:
		BuildApproach(job);
		break;
	}
}

// Several facilities share the ident: keep the one closest to the aircraft and ask again with its region
void OnConflict(const JobPtr& job)
{
	bool isFix = job->kind == Kind::Waypoint || (job->kind == Kind::Airway && job->airwayPhase == 0);

	std::vector<SIMCONNECT_FACILITY_MINIMAL> list;
	for (const SIMCONNECT_FACILITY_MINIMAL& c : job->candidates)
	{
		if (!isFix || job->icaoType == 0 || c.icao.Type == job->icaoType)
			list.push_back(c);
	}

	if (job->kind == Kind::Airway && job->airwayPhase != 0)
	{
		// Should not happen while walking an airway (region and type are known): stop this direction
		OnAirwayData(job, false);
		return;
	}

	if (!isFix || list.empty() || job->resolvedConflict)
	{
		FinishError(job, HTTP_NOT_FOUND, "Not found: " + (isFix ? job->ident : job->airport));
		return;
	}

	double lat = 0, lon = 0;
	bool havePosition = g_GetAircraftPosition && g_GetAircraftPosition(lat, lon);

	size_t best = 0;
	double bestDistance = 1e30;
	std::vector<std::string> items;
	for (size_t i = 0; i < list.size(); ++i)
	{
		const SIMCONNECT_FACILITY_MINIMAL& c = list[i];
		double distance = havePosition ? DistanceNm(lat, lon, c.lla.Latitude, c.lla.Longitude) : 0.0;
		if (havePosition && distance < bestDistance)
		{
			bestDistance = distance;
			best = i;
		}
		items.push_back("{\"ident\":" + JStr(FIXED(c.icao.Ident)) +
			",\"region\":" + JStr(FIXED(c.icao.Region)) +
			",\"icaoType\":" + JStr(std::string(1, c.icao.Type)) +
			",\"latitude\":" + JNum(c.lla.Latitude, 8) +
			",\"longitude\":" + JNum(c.lla.Longitude, 8) +
			",\"distanceFromAircraft\":" + (havePosition ? JNum(distance, 1) : "null") + "}");
	}

	job->alternatives = JArray(items);
	job->resolvedConflict = true;
	job->region = FIXED(list[best].icao.Region);
	job->icaoType = list[best].icao.Type;
	Issue(job, DEF_WAYPOINT, job->ident, job->region, job->icaoType);
}

std::map<std::string, std::string> ParseQuery(const std::string& query)
{
	auto decode = [](const std::string& text)
	{
		std::string out;
		for (size_t i = 0; i < text.size(); ++i)
		{
			if (text[i] == '+')
				out += ' ';
			else if (text[i] == '%' && i + 2 < text.size() && isxdigit((unsigned char)text[i + 1]) && isxdigit((unsigned char)text[i + 2]))
			{
				out += (char)strtol(text.substr(i + 1, 2).c_str(), nullptr, 16);
				i += 2;
			}
			else
				out += text[i];
		}
		return out;
	};

	std::map<std::string, std::string> params;
	size_t pos = 0;
	while (pos <= query.size())
	{
		size_t end = query.find('&', pos);
		if (end == std::string::npos)
			end = query.size();
		std::string pair = query.substr(pos, end - pos);
		size_t eq = pair.find('=');
		if (!pair.empty())
		{
			std::string key = decode(pair.substr(0, eq));
			std::string value = eq == std::string::npos ? "" : decode(pair.substr(eq + 1));
			params[Upper(key)] = Trim(value);
		}
		pos = end + 1;
	}
	return params;
}

} // namespace

#pragma region Window thread

void NavData_Setup(HWND hWnd, std::function<bool(double&, double&)> getAircraftPosition)
{
	g_hWnd = hWnd;
	g_GetAircraftPosition = getAircraftPosition;
}

namespace
{

void Add(SIMCONNECT_DATA_DEFINITION_ID def, const char* field)
{
	SimConnect_AddToFacilityDefinition(g_hSim, def, field);
	DWORD sendId = 0;
	if (SimConnect_GetLastSentPacketID(g_hSim, &sendId) == S_OK)
		g_DefinitionSendIds[sendId] = field;
}

void AddLegFields(SIMCONNECT_DATA_DEFINITION_ID def, const char* legObject)
{
	static const char* fields[] = { "TYPE", "FIX_ICAO", "FIX_REGION", "FIX_TYPE", "FIX_LATITUDE", "FIX_LONGITUDE", "FIX_ALTITUDE",
		"FLY_OVER", "DISTANCE_MINUTE", "TRUE_DEGREE", "TURN_DIRECTION", "COURSE", "ROUTE_DISTANCE", "APPROACH_ALT_DESC",
		"ALTITUDE1", "ALTITUDE2", "SPEED_LIMIT", "VERTICAL_ANGLE", "IS_IAF", "IS_IF", "IS_FAF", "IS_MAP" };

	Add(def, (std::string("OPEN ") + legObject).c_str());
	for (const char* field : fields)
		Add(def, field);
	Add(def, (std::string("CLOSE ") + legObject).c_str());
}

void AddAirportFields(SIMCONNECT_DATA_DEFINITION_ID def)
{
	Add(def, "OPEN AIRPORT");
	Add(def, "LATITUDE");
	Add(def, "LONGITUDE");
	Add(def, "ALTITUDE");
	Add(def, "NAME");
}

void AddProcedureDefinition(SIMCONNECT_DATA_DEFINITION_ID def, const char* procObject)
{
	AddAirportFields(def);
	Add(def, (std::string("OPEN ") + procObject).c_str());
	Add(def, "NAME");
	Add(def, "N_RUNWAY_TRANSITIONS");
	Add(def, "N_ENROUTE_TRANSITIONS");
	Add(def, "N_APPROACH_LEGS");

	Add(def, "OPEN RUNWAY_TRANSITION");
	Add(def, "RUNWAY_NUMBER");
	Add(def, "RUNWAY_DESIGNATOR");
	Add(def, "N_APPROACH_LEGS");
	AddLegFields(def, "APPROACH_LEG");
	Add(def, "CLOSE RUNWAY_TRANSITION");

	Add(def, "OPEN ENROUTE_TRANSITION");
	Add(def, "NAME");
	Add(def, "N_APPROACH_LEGS");
	AddLegFields(def, "APPROACH_LEG");
	Add(def, "CLOSE ENROUTE_TRANSITION");

	AddLegFields(def, "APPROACH_LEG");
	Add(def, (std::string("CLOSE ") + procObject).c_str());
	Add(def, "CLOSE AIRPORT");
}

} // namespace

void NavData_OnConnected(HANDLE hSimConnect)
{
	g_hSim = hSimConnect;
	g_DefinitionSendIds.clear();
	g_DefinitionErrors.clear();

	// Waypoint with the airways that go through it
	Add(DEF_WAYPOINT, "OPEN WAYPOINT");
	for (const char* field : { "LATITUDE", "LONGITUDE", "ALTITUDE", "TYPE", "MAGVAR", "ICAO", "REGION", "IS_TERMINAL_WPT", "N_ROUTES" })
		Add(DEF_WAYPOINT, field);
	Add(DEF_WAYPOINT, "OPEN ROUTE");
	for (const char* field : { "NEXT_ICAO", "NEXT_REGION", "NEXT_TYPE", "PREV_ICAO", "PREV_REGION", "PREV_TYPE", "NEXT_ALTITUDE", "PREV_ALTITUDE", "NAME", "TYPE" })
		Add(DEF_WAYPOINT, field);
	Add(DEF_WAYPOINT, "CLOSE ROUTE");
	Add(DEF_WAYPOINT, "CLOSE WAYPOINT");

	AddProcedureDefinition(DEF_DEPARTURE, "DEPARTURE");
	AddProcedureDefinition(DEF_ARRIVAL, "ARRIVAL");

	AddAirportFields(DEF_APPROACH);
	Add(DEF_APPROACH, "OPEN APPROACH");
	for (const char* field : { "TYPE", "SUFFIX", "RUNWAY_NUMBER", "RUNWAY_DESIGNATOR", "FAF_ICAO", "FAF_REGION",
		"N_TRANSITIONS", "N_FINAL_APPROACH_LEGS", "N_MISSED_APPROACH_LEGS" })
		Add(DEF_APPROACH, field);
	Add(DEF_APPROACH, "OPEN APPROACH_TRANSITION");
	for (const char* field : { "TYPE", "IAF_ICAO", "IAF_REGION", "NAME", "N_APPROACH_LEGS" })
		Add(DEF_APPROACH, field);
	AddLegFields(DEF_APPROACH, "APPROACH_LEG");
	Add(DEF_APPROACH, "CLOSE APPROACH_TRANSITION");
	AddLegFields(DEF_APPROACH, "FINAL_APPROACH_LEG");
	AddLegFields(DEF_APPROACH, "MISSED_APPROACH_LEG");
	Add(DEF_APPROACH, "CLOSE APPROACH");
	Add(DEF_APPROACH, "CLOSE AIRPORT");

	g_Connected = true;
}

void NavData_OnDisconnected()
{
	g_Connected = false;
	g_hSim = NULL;

	std::vector<JobPtr> jobs = g_Jobs;
	for (const JobPtr& job : jobs)
		FinishError(job, HTTP_UNAVAILABLE, "Simulator disconnected");
	g_JobsByRequest.clear();
	g_JobsBySendId.clear();
}

bool NavData_OnSimConnectMessage(SIMCONNECT_RECV* pData, DWORD cbData)
{
	switch (pData->dwID)
	{
	case SIMCONNECT_RECV_ID_FACILITY_DATA:
	{
		SIMCONNECT_RECV_FACILITY_DATA* msg = (SIMCONNECT_RECV_FACILITY_DATA*)pData;
		auto it = g_JobsByRequest.find(msg->UserRequestId);
		if (it == g_JobsByRequest.end())
			return true;

		const size_t offset = offsetof(SIMCONNECT_RECV_FACILITY_DATA, Data);
		const char* begin = (const char*)&msg->Data;
		size_t size = cbData > offset ? cbData - offset : 0;

		Node node;
		node.id = msg->UniqueRequestId;
		node.parent = msg->ParentUniqueRequestId;
		node.type = msg->Type;
		node.data.assign(begin, begin + size);
		it->second->nodes.push_back(std::move(node));
		return true;
	}

	case SIMCONNECT_RECV_ID_FACILITY_DATA_END:
	{
		SIMCONNECT_RECV_FACILITY_DATA_END* msg = (SIMCONNECT_RECV_FACILITY_DATA_END*)pData;
		auto it = g_JobsByRequest.find(msg->RequestId);
		if (it == g_JobsByRequest.end())
			return true;

		JobPtr job = it->second;
		OnRequestDone(job, true);
		return true;
	}

	case SIMCONNECT_RECV_ID_FACILITY_MINIMAL_LIST:
	{
		SIMCONNECT_RECV_FACILITY_MINIMAL_LIST* msg = (SIMCONNECT_RECV_FACILITY_MINIMAL_LIST*)pData;
		auto it = g_JobsByRequest.find(msg->dwRequestID);
		if (it == g_JobsByRequest.end())
			return true;

		JobPtr job = it->second;
		for (DWORD i = 0; i < msg->dwArraySize; ++i)
			job->candidates.push_back(msg->rgData[i]);

		// The list may come in several parts
		if (msg->dwEntryNumber + 1 >= msg->dwOutOf)
			OnConflict(job);
		return true;
	}

	case SIMCONNECT_RECV_ID_EXCEPTION:
	{
		SIMCONNECT_RECV_EXCEPTION* msg = (SIMCONNECT_RECV_EXCEPTION*)pData;

		auto def = g_DefinitionSendIds.find(msg->dwSendID);
		if (def != g_DefinitionSendIds.end())
		{
			g_DefinitionErrors.push_back(def->second);
			return true;
		}

		auto it = g_JobsBySendId.find(msg->dwSendID);
		if (it == g_JobsBySendId.end())
			return false;

		JobPtr job = it->second;
		if (job->kind == Kind::Airway && job->airwayPhase != 0)
			OnAirwayData(job, false);
		else
			FinishError(job, HTTP_NOT_FOUND, "Not found in the simulator database: " +
				((job->kind == Kind::Waypoint || job->kind == Kind::Airway) ? job->ident : job->airport));
		return true;
	}
	}

	return false;
}

void NavData_OnTimer()
{
	ULONGLONG now = GetTickCount64();
	std::vector<JobPtr> jobs = g_Jobs;
	for (const JobPtr& job : jobs)
	{
		if (now > job->deadline)
			FinishError(job, HTTP_TIMEOUT, "The simulator did not answer in time");
	}
}

void NavData_OnJobMessage(LPARAM lParam)
{
	std::unique_ptr<JobPtr> holder((JobPtr*)lParam);
	JobPtr job = *holder;

	if (g_hSim == NULL)
	{
		FinishError(job, HTTP_UNAVAILABLE, "Simulator not connected");
		return;
	}

	job->deadline = GetTickCount64() + job->timeoutMs;
	g_Jobs.push_back(job);
	Start(job);
}

#pragma endregion

#pragma region HTTP thread

bool NavData_HandleHttp(const std::string& rawPath, const std::string& query, std::string& status, std::string& body)
{
	std::string path = rawPath;
	if (path.size() > 1 && path.back() == '/')
		path.pop_back();

	auto job = std::make_shared<Job>();
	if (path == "/api/waypoint") job->kind = Kind::Waypoint;
	else if (path == "/api/airway") job->kind = Kind::Airway;
	else if (path == "/api/sid") job->kind = Kind::Departure;
	else if (path == "/api/star") job->kind = Kind::Arrival;
	else if (path == "/api/approach") job->kind = Kind::Approach;
	else return false;

	std::map<std::string, std::string> params = ParseQuery(query);
	auto param = [&](const char* key) { auto it = params.find(key); return it == params.end() ? std::string() : Upper(it->second); };

	auto missing = [&](const char* key)
	{
		status = HTTP_BAD_REQUEST;
		body = ErrorJson(std::string("Missing parameter '") + key + "'");
		return true;
	};

	if (job->kind == Kind::Waypoint || job->kind == Kind::Airway)
	{
		job->ident = param("IDENT");
		job->region = param("REGION");
		if (job->ident.empty())
			return missing("ident");

		std::string type = param("TYPE");
		if (!type.empty())
		{
			if (type.size() != 1 || (type[0] != 'W' && type[0] != 'V' && type[0] != 'N'))
			{
				status = HTTP_BAD_REQUEST;
				body = ErrorJson("Parameter 'type' must be W (waypoint), V (VOR) or N (NDB)");
				return true;
			}
			job->icaoType = type[0];
		}

		if (job->kind == Kind::Airway)
		{
			job->name = param("NAME");
			if (job->name.empty())
				return missing("name");
			job->timeoutMs = AIRWAY_TIMEOUT_MS;
		}
	}
	else
	{
		job->airport = param("AIRPORT");
		if (job->airport.empty())
			return missing("airport");
		job->name = param("NAME");
		job->runway = param("RUNWAY");
		job->transition = param("TRANSITION");
	}

	if (!g_Connected || g_hWnd == NULL)
	{
		status = HTTP_UNAVAILABLE;
		body = ErrorJson("Simulator not connected");
		return true;
	}

	JobPtr* message = new JobPtr(job);
	if (!PostMessageW(g_hWnd, WM_USER_NAVDATA, 0, (LPARAM)message))
	{
		delete message;
		status = HTTP_UNAVAILABLE;
		body = ErrorJson("The application is closing");
		return true;
	}

	std::unique_lock<std::mutex> lock(job->mutex);
	if (!job->cv.wait_for(lock, std::chrono::milliseconds(job->timeoutMs + 5000), [&] { return job->done; }))
	{
		status = HTTP_TIMEOUT;
		body = ErrorJson("The simulator did not answer in time");
		return true;
	}

	status = job->status;
	body = job->body;
	return true;
}

#pragma endregion
