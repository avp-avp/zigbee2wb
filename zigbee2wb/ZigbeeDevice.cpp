#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

#include "ZigbeeDevice.h"
#include "JsonUtils.h"

const char *CZigbeeDevice::LAST_SEEN = "lastSeen";
const char *CZigbeeDevice::RAW = "raw";

CZigbeeDevice::CZigbeeDevice(const string &name, const CExposeMap &exposes,
	const CModelTemplate *modelTemplate, const string_vector &actionFields, bool isGroup)
	:m_Name(name), m_WbDevice(CWbDevice::MakeId(name), name, isGroup), m_Exposes(exposes),
	m_ActionFields(actionFields), m_JsonControl(false)
{
	if (modelTemplate) {
		m_Rules = modelTemplate->controls;
		m_JsonControl = modelTemplate->jsonControl;
	}

	if (!isGroup)
		m_WbDevice.addControl(LAST_SEEN, CWBControl::Text, true);
	if (m_JsonControl)
		m_WbDevice.addControl(RAW, CWBControl::Text, true);

	for_each_const(CExposeMap, m_Exposes, i) {
		const CExpose &expose = i->second;

		if (expose.isOnOff()) {
			// The on/off payloads announced by the device win over the config.
			CControlRule &rule = m_Rules[expose.name];
			rule.type = CWBControl::Switch;
			rule.valueMap = CValueMap();
			rule.valueMap.add(expose.valueOn, "1");
			rule.valueMap.add(expose.valueOff, "0");
		}
		else if (expose.type == "enum" && isActionField(expose.name)) {
			// Every possible action becomes a push button.
			for (const Json::Value &value : expose.values)
				m_WbDevice.addControl(JsonString(value), CWBControl::PushButton, true);
		}
	}

	// Set-only values have no state report. Groups also need writable controls
	// before their first command, which may be what produces the first report.
	for_each_const(CExposeMap, m_Exposes, i) {
		if (i->second.isSettable() && (isGroup || !i->second.isPublished()))
			createControl(i->first);
	}
}

const CControlRule *CZigbeeDevice::findRule(const string &control) const
{
	CControlRules::const_iterator i = m_Rules.find(control);
	return i == m_Rules.end() ? NULL : &i->second;
}

const CExpose *CZigbeeDevice::findExpose(const string &name) const
{
	CExposeMap::const_iterator i = m_Exposes.find(name);
	return i == m_Exposes.end() ? NULL : &i->second;
}

bool CZigbeeDevice::isActionField(const string &name) const
{
	return find(m_ActionFields.begin(), m_ActionFields.end(), name) != m_ActionFields.end();
}

bool CZigbeeDevice::createControl(const string &name)
{
	const CExpose *expose = findExpose(name);
	if (!expose)
		return false;

	const CControlRule *rule = findRule(name);
	const CUnit unit = GetUnit(expose->unit, name);
	CWbControl &control = m_WbDevice.addControl(name,
		rule ? rule->type : GuessControlType(*expose), !expose->isSettable());

	if (rule && rule->max > 0)
		control.setMax(rule->max);
	else if (expose->hasMax)
		control.setMax(expose->valueMax * unit.scale);

	if (expose->hasMin)
		control.setMin(expose->valueMin * unit.scale);

	control.units = unit.wbUnits;
	if (unit.scale != 1.0)
		m_UnitScales[name] = unit.scale;

	if (expose->type == "enum" && control.type == CWBControl::Text && !isActionField(name)) {
		for (const Json::Value &option : expose->values) {
			const string zigbeeValue = JsonString(option);
			string value = zigbeeValue;
			if (rule)
				rule->valueMap.toWb(value, value);
			const auto title = expose->valueTitles.find(zigbeeValue);
			control.enumValues[value] = {option, title == expose->valueTitles.end() ? zigbeeValue : title->second};
		}
	}

	if (expose->type == "numeric") {
		const bool measurement = control.readonly &&
			(unit.wbUnits == "deg C" || unit.wbUnits == "%, RH");
		const bool hasDecimals = rule && rule->decimals >= 0;
		const double step = expose->valueStep * unit.scale;

		const bool writableStep = step > 0 && !control.readonly;
		if (hasDecimals)
			control.decimals = rule->decimals;
		else if (measurement)
			control.decimals = 1;
		else if (!writableStep)
			control.decimals = unit.decimals;

		if (writableStep)
			control.precision = step;
		else if (hasDecimals || measurement)
			control.precision = pow(10.0, -control.decimals);
		else
			control.precision = step;
	}

	return true;
}

static string ExpandDecimalExponent(const string &value)
{
	const size_t exponent = value.find('e');
	if (exponent == string::npos)
		return value;

	const string sign = value[0] == '-' ? "-" : "";
	string digits = value.substr(sign.size(), exponent - sign.size());
	const size_t point = digits.find('.');
	int decimalPosition = static_cast<int>(point == string::npos ? digits.size() : point);
	decimalPosition += stoi(value.substr(exponent + 1));
	if (point != string::npos)
		digits.erase(point, 1);

	if (decimalPosition <= 0)
		return sign + "0." + string(-decimalPosition, '0') + digits;
	if (static_cast<size_t>(decimalPosition) >= digits.size())
		return sign + digits + string(decimalPosition - digits.size(), '0');

	digits.insert(decimalPosition, 1, '.');
	return sign + digits;
}

static string FormatEnergy(double number, const string &fallback)
{
	ostringstream formatted;
	formatted.imbue(locale::classic());
	// Use the fewest significant digits that still reproduce the input double.
	for (int digits = 1; digits <= numeric_limits<double>::max_digits10; ++digits) {
		formatted.str("");
		formatted << setprecision(digits) << number;

		const string candidate = formatted.str();
		istringstream parsed(candidate);
		parsed.imbue(locale::classic());
		double roundTrip;
		if (parsed >> roundTrip && roundTrip == number)
			return ExpandDecimalExponent(candidate);
	}
	return fallback;
}

string CZigbeeDevice::toWb(const string &control, const Json::Value &json) const
{
	const string value = JsonString(json);
	string result;
	const CControlRule *rule = findRule(control);
	if (rule && rule->valueMap.toWb(value, result))
		return result;

	const CWbControl &target = *m_WbDevice.findControl(control);
	const int decimals = target.decimals;
	CUnitScales::const_iterator scale = m_UnitScales.find(control);
	if (decimals < 0 && scale == m_UnitScales.end()) {
		if (target.type == CWBControl::Generic && target.units == "kWh" && json.type() == Json::realValue)
			return FormatEnergy(json.asDouble(), value);
		return value;
	}

	double number;
	if (json.isNumeric()) {
		number = json.asDouble();
	}
	else {
		const char *start = value.c_str();
		char *end = NULL;
		number = strtod(start, &end);
		if (end == start || *end != 0 || !isfinite(number))
			return value;
	}

	if (scale != m_UnitScales.end())
		number *= scale->second;
	if (decimals < 0)
		return ToJson(JsonNumber(number));

	ostringstream formatted;
	formatted.imbue(locale::classic());
	formatted << fixed << setprecision(decimals) << number;
	return formatted.str();
}

// zigbee2mqtt expects values of the same JSON type it publishes:
// numbers for numeric exposes, the announced payloads for binary ones.
Json::Value CZigbeeDevice::toZigbee(const string &control, const string &value) const
{
	string text = value;
	const CControlRule *rule = findRule(control);
	const bool mapped = rule && rule->valueMap.toZigbee(value, text);

	const CExpose *expose = findExpose(control);
	if (expose && expose->isOnOff()) {
		if (text == expose->valueOn)  return expose->jsonOn;
		if (text == expose->valueOff) return expose->jsonOff;
	}

	if (expose && expose->type == "numeric" && !text.empty()) {
		char *end = NULL;
		double number = strtod(text.c_str(), &end);
		if (*end == 0 && isfinite(number)) {
			CUnitScales::const_iterator scale = m_UnitScales.find(control);
			if (!mapped && scale != m_UnitScales.end())
				number /= scale->second;
			return JsonNumber(number);
		}
	}

	return Json::Value(text);
}

bool CZigbeeDevice::buildSetPayload(const string &control, const string &value, string &payload) const
{
	const CWbControl *target = m_WbDevice.findControl(control);
	if (!target || target->readonly)
		return false;

	Json::Value request(Json::objectValue);
	if (target->enumValues.empty()) {
		request[control] = toZigbee(control, value);
	}
	else {
		auto option = target->enumValues.find(value);
		if (option == target->enumValues.end())
			return false;
		request[control] = option->second.zigbeeValue;
	}
	payload = ToJson(request);
	return true;
}

bool CZigbeeDevice::applyState(const Json::Value &state, const string &rawPayload, long long nowMs)
{
	bool controlsAdded = false;

	if (m_JsonControl)
		m_WbDevice.set(RAW, rawPayload);

	Json::Value::Members names;
	if (state.isObject())
		names = state.getMemberNames();

	for_each_const(Json::Value::Members, names, i) {
		const string &name = *i;
		const Json::Value &json = state[name];

		if (json.isArray() || json.isObject())
			continue;

		if (!m_WbDevice.hasControl(name)) {
			if (!createControl(name))
				continue;
			controlsAdded = true;
		}

		string value = toWb(name, json);
		m_WbDevice.set(name, value);

		// An action presses the push button named after it.
		const CWbControl *button = isActionField(name) ? m_WbDevice.findControl(value) : NULL;
		if (button && button->isPushButton())
			m_WbDevice.set(value, "1");
	}

	if (!m_WbDevice.hasControl(LAST_SEEN))
		return controlsAdded;

	// zigbee2mqtt adds "last_seen" when the advanced.last_seen option is enabled.
	string lastSeen = state.isObject() ? JsonString(state["last_seen"]) : "";
	if (lastSeen.empty()) {
		char buffer[32];
		snprintf(buffer, sizeof(buffer), "%lld", nowMs);
		lastSeen = buffer;
	}
	m_WbDevice.set(LAST_SEEN, lastSeen);

	return controlsAdded;
}
