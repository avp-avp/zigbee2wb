#include "Exposes.h"
#include "JsonUtils.h"

CExpose::CExpose()
	:access(0), hasMin(false), hasMax(false), valueMin(0), valueMax(0), valueStep(0)
{
}

bool CExpose::isOnOff() const
{
	return (type == "switch" || type == "binary") && valueOn != "" && valueOff != "";
}

bool CExpose::operator==(const CExpose &other) const
{
	return name == other.name && type == other.type && unit == other.unit && access == other.access &&
		hasMin == other.hasMin && hasMax == other.hasMax &&
		(!hasMin || valueMin == other.valueMin) && (!hasMax || valueMax == other.valueMax) &&
		valueStep == other.valueStep && jsonOn == other.jsonOn && jsonOff == other.jsonOff &&
		values == other.values && valueTitles == other.valueTitles;
}

static void AddExpose(const Json::Value &json, CExposeMap &result,
	const string *groupEndpoint, const string &parentEndpoint = "")
{
	CExpose expose;
	expose.name = JsonString(json["property"]);
	if (expose.name.empty())
		return;

	expose.type = JsonString(json["type"]);
	if (groupEndpoint) {
		if (expose.type != "binary" && expose.type != "numeric" && expose.type != "enum" && expose.type != "text")
			return;

		string endpoint = JsonString(json["endpoint"]);
		if (endpoint.empty())
			endpoint = parentEndpoint;
		if (!endpoint.empty()) {
			if (endpoint != *groupEndpoint)
				return;
			const string suffix = "_" + endpoint;
			if (expose.name.size() > suffix.size() &&
				expose.name.compare(expose.name.size() - suffix.size(), suffix.size(), suffix) == 0)
				expose.name.erase(expose.name.size() - suffix.size());
		}
	}
	expose.unit     = JsonString(json["unit"]);
	expose.access   = JsonInt(json["access"]);
	const Json::Value &min = json["value_min"];
	const Json::Value &max = json["value_max"];
	const Json::Value &step = json["value_step"];
	expose.hasMin = min.isNumeric();
	expose.hasMax = max.isNumeric();
	if (expose.hasMin)
		expose.valueMin = min.asDouble();
	if (expose.hasMax)
		expose.valueMax = max.asDouble();
	if (step.isNumeric() && step.asDouble() > 0)
		expose.valueStep = step.asDouble();
	expose.valueOn  = JsonString(json["value_on"]);
	expose.valueOff = JsonString(json["value_off"]);
	expose.jsonOn   = json["value_on"];
	expose.jsonOff  = json["value_off"];

	const Json::Value &values = json["values"];
	if (values.isArray()) {
		for (Json::ArrayIndex i = 0; i < values.size(); i++) {
			const Json::Value &value = values[i];
			if (value.isString() || value.isNumeric())
				expose.values.push_back(value);
		}
	}

	result[expose.name] = expose;
}

static void ParseExposes(const Json::Value &exposes, CExposeMap &result, const string *groupEndpoint)
{
	if (!exposes.isArray())
		return;

	for (Json::ArrayIndex i = 0; i < exposes.size(); i++) {
		const Json::Value &expose = exposes[i];
		if (!expose.isObject())
			continue;

		const Json::Value &features = expose["features"];
		if (!JsonString(expose["property"]).empty() || !features.isArray()) {
			AddExpose(expose, result, groupEndpoint);
			continue;
		}

		const string parentEndpoint = groupEndpoint ? JsonString(expose["endpoint"]) : "";
		for (Json::ArrayIndex feature = 0; feature < features.size(); feature++) {
			if (features[feature].isObject())
				AddExpose(features[feature], result, groupEndpoint, parentEndpoint);
		}
	}
}

void ParseExposes(const Json::Value &exposes, CExposeMap &result)
{
	ParseExposes(exposes, result, NULL);
}

void ParseGroupMemberExposes(const Json::Value &exposes, const string &endpoint, CExposeMap &result)
{
	ParseExposes(exposes, result, &endpoint);
}

CWBControl::ControlType GuessControlType(const CExpose &expose)
{
	if (expose.type == "binary")
		return CWBControl::Switch;

	if (expose.type == "numeric") {
		// A slider makes sense only for a value that can be changed and has a limit.
		// Everything else is a generic value; what it measures is told by its units.
		return expose.isSettable() && expose.hasMax && expose.valueMax > 0
			? CWBControl::Range : CWBControl::Generic;
	}

	return CWBControl::Text;
}
