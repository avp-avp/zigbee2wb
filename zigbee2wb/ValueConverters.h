// Value conversion between zigbee2mqtt and Wiren Board representations.
#pragma once
#include "zigbee2wb.h"

// Bidirectional dictionary of textual values, e.g. "ON" <-> "1".
class CValueMap
{
	string_map m_ToWb, m_ToZigbee;

public:
	void add(const string &zigbeeValue, const string &wbValue);
	bool empty() const { return m_ToWb.empty(); }

	// Both return false and leave `result` untouched when there is no mapping.
	bool toWb(const string &zigbeeValue, string &result) const;
	bool toZigbee(const string &wbValue, string &result) const;
};

// How a zigbee2mqtt unit is shown in Wiren Board.
struct CUnit
{
	string wbUnits;                // value of the "units" meta; empty when there is no match
	double scale;                 // multiply Zigbee values by this to get WB values
	int decimals;                 // display format for a converted value, or -1

	CUnit() :scale(1.0), decimals(-1) {}
};

// Maps a zigbee2mqtt unit (degrees Celsius, "hPa", "mV", ...) of the given property to the
// units of the Wiren Board MQTT conventions.
CUnit GetUnit(const string &zigbeeUnit, const string &property);
