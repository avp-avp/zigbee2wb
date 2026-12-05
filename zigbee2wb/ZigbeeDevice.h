// One zigbee2mqtt device mirrored as a Wiren Board device.
#pragma once
#include "zigbee2wb.h"
#include "Exposes.h"
#include "Settings.h"
#include "WbDevice.h"

class CZigbeeDevice
{
	typedef map<string, double> CUnitScales;

	string m_Name;
	CWbDevice m_WbDevice;
	CExposeMap m_Exposes;
	CControlRules m_Rules;
	CUnitScales m_UnitScales;
	string_vector m_ActionFields;
	bool m_JsonControl;

public:
	static const char *LAST_SEEN;   // control with the time of the last message
	static const char *RAW;         // control with the whole state payload

	// name is the zigbee2mqtt friendly name; modelTemplate may be NULL.
	// Controls for the values a device reports are not created here: each one
	// appears when the value is reported for the first time. Groups can expose
	// writable controls immediately, even before Zigbee2MQTT reports state.
	CZigbeeDevice(const string &name, const CExposeMap &exposes,
		const CModelTemplate *modelTemplate, const string_vector &actionFields, bool isGroup = false);

	const string &name() const { return m_Name; }
	CWbDevice &wbDevice() { return m_WbDevice; }

	// Creates a control from its current expose, including before a state report.
	bool createControl(const string &name);

	// Applies a state payload published by zigbee2mqtt. nowMs is stored as the
	// last seen time unless the payload carries its own "last_seen".
	// Returns true when new controls appeared and the device has to be described again.
	bool applyState(const Json::Value &state, const string &rawPayload, long long nowMs);

	// Builds the zigbee2mqtt "set" payload for a value written to a Wiren Board
	// control. Returns false when the control cannot be written.
	bool buildSetPayload(const string &control, const string &value, string &payload) const;

private:
	const CControlRule *findRule(const string &control) const;
	const CExpose *findExpose(const string &name) const;
	bool isActionField(const string &name) const;
	string toWb(const string &control, const Json::Value &value) const;
	Json::Value toZigbee(const string &control, const string &value) const;
};
