#include <algorithm>
#include <chrono>
#include <exception>

#include "Bridge.h"
#include "JsonUtils.h"
#include "Topics.h"

static long long SystemClockMs()
{
	using namespace std::chrono;
	return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

const char *CBridge::REFRESH = "refresh";
const char *CBridge::SYNC_TOPIC = "/zigbee2wb/sync";

CBridge::CBridge(const CSettings &settings, IMqttTransport *transport, CLog *log)
	:m_Settings(settings), m_Transport(transport), m_Log(log), m_Clock(SystemClockMs),
	m_BridgeDevice("zigbee", "Zigbee"), m_Refreshing(false), m_SyncCounter(0)
{
	m_BridgeDevice.addControl("state", CWBControl::Text, true);
	m_BridgeDevice.addControl("log_level", CWBControl::Text, true);
	m_BridgeDevice.addControl("permit_join", CWBControl::Switch, false);
	m_BridgeDevice.addControl("log", CWBControl::Text, true);
	m_BridgeDevice.addControl(REFRESH, CWBControl::PushButton, false);
}

CZigbeeDevice *CBridge::findDevice(const string &name) const
{
	CDevices::const_iterator i = m_Devices.find(name);
	return i == m_Devices.end() ? NULL : i->second.get();
}

void CBridge::onConnect()
{
	m_Transport->subscribe(SYNC_TOPIC);
	m_Transport->subscribe(DeviceDriverFilter());
	m_Transport->subscribe(DeviceMetaFilter());
	subscribeToCommands(m_BridgeDevice);

	if (m_Refreshing) {
		// The connection was lost in the middle of a refresh: start it over.
		beginCleanup();
		return;
	}

	for_each_const(CDevices, m_Devices, device)
		subscribeToCommands(device->second->wbDevice());

	publishDevice(m_BridgeDevice);
	subscribeToZigbee();
}

// zigbee2mqtt keeps its device and group lists and bridge state retained, so
// (re)subscribing makes the broker send them again.
void CBridge::subscribeToZigbee()
{
	m_Transport->subscribe(ZigbeeFilter(m_Settings.baseTopic));
}

void CBridge::onMessage(const string &topic, const string &payload, bool retained)
{
	m_Log->Printf(5, "CBridge::onMessage(%s=%s)", topic.c_str(), payload.c_str());

	try
	{
		dispatch(topic, payload, retained);
	}
	catch (CHaException &ex)
	{
		m_Log->Printf(0, "Exception %s (%d) on %s", ex.GetMsg().c_str(), ex.GetCode(), topic.c_str());
	}
	catch (std::exception &ex)
	{
		m_Log->Printf(0, "Exception %s on %s", ex.what(), topic.c_str());
	}
}

void CBridge::dispatch(const string &topic, const string &payload, bool retained)
{
	if (topic == SYNC_TOPIC) {
		if (m_Refreshing && payload == m_SyncToken)
			finishCleanup();
		return;
	}

	CTopic parsed = ParseTopic(m_Settings.baseTopic, topic);

	if (m_Refreshing) {
		// Nothing is created until the broker is clean, see beginCleanup().
		cleanUp(topic, payload, retained);
		trackDriver(parsed, payload);
		return;
	}

	switch (parsed.kind)
	{
	case CTopic::BridgeState:    onBridgeState(payload); break;
	case CTopic::BridgeLogging:  onBridgeLogging(payload); break;
	case CTopic::BridgeInfo:     onBridgeInfo(payload); break;
	case CTopic::BridgeDevices:  onBridgeDevices(payload); break;
	case CTopic::BridgeGroups:   onBridgeGroups(payload); break;
	case CTopic::DeviceState:    onDeviceState(parsed.device, payload, retained); break;
	case CTopic::ControlCommand: onControlCommand(parsed.device, parsed.control, payload, retained); break;
	case CTopic::DeviceDriver:
	case CTopic::DeviceMeta:     trackDriver(parsed, payload); break;
	case CTopic::Unknown:
		break;
	}
}

void CBridge::onBridgeState(const string &payload)
{
	// {"state": "online"}; plain "online"/"offline" in zigbee2mqtt 1.x.
	string state = payload;
	if (!payload.empty() && payload[0] == '{')
		state = JsonString(ParseJson(payload)["state"]);

	m_BridgeDevice.set("state", state);
	publishChanges();
}

void CBridge::onBridgeLogging(const string &payload)
{
	Json::Value log = ParseJson(payload);
	string level = JsonString(log["level"]);
	if (level == "warning" || level == "error") {
		m_BridgeDevice.set("log", JsonString(log["message"]));
		publishChanges();
	}
}

static string_map ReadHomeAssistantTitles(const Json::Value &entities)
{
	string_map titles;
	if (!entities.isObject())
		return titles;

	for (auto entity = entities.begin(); entity != entities.end(); ++entity) {
		if (!entity->isObject())
			continue;
		const Json::Value &homeAssistant = (*entity)["homeassistant"];
		if (homeAssistant.isObject() && homeAssistant["name"].isString()) {
			const string name = homeAssistant["name"].asString();
			if (!name.empty())
				titles.emplace(entity.name(), name);
		}
	}
	return titles;
}

static string EntityTitle(const string_map &titles, const string &key, const string &friendlyName)
{
	const auto title = titles.find(key);
	return title == titles.end() ? friendlyName : title->second;
}

void CBridge::onBridgeInfo(const string &payload)
{
	const Json::Value info = ParseJson(payload);
	if (!info.isObject())
		return;
	const Json::Value &permitJoin = info["permit_join"];

	m_BridgeDevice.set("log_level", JsonString(info["log_level"]));
	m_BridgeDevice.set("permit_join", permitJoin.isBool() && permitJoin.asBool() ? "1" : "0");
	publishChanges();

	const Json::Value &config = info["config"];
	if (!config.isObject())
		return;

	m_DeviceTitles = ReadHomeAssistantTitles(config["devices"]);
	m_GroupTitles = ReadHomeAssistantTitles(config["groups"]);

	const Json::Value &devices = m_DeviceCatalog;
	for (auto entry = devices.begin(); entry != devices.end(); ++entry) {
		const string name = JsonString((*entry)["friendly_name"]);
		CZigbeeDevice *device = findDevice(name);
		if (device && !m_Groups.count(name))
			updateDeviceTitle(device->wbDevice(), EntityTitle(m_DeviceTitles, entry.name(), name));
	}
	for (const auto &group : m_Groups)
		updateDeviceTitle(m_Devices.at(group.first)->wbDevice(),
			EntityTitle(m_GroupTitles, to_string(group.second.id), group.first));
}

bool CBridge::isReady(const Json::Value &info)
{
	if (JsonString(info["type"]) == "Coordinator" || JsonString(info["friendly_name"]).empty())
		return false;

	// "interview_completed" is deprecated in favour of "interview_state".
	if (info.isMember("interview_state"))
		return JsonString(info["interview_state"]) == "SUCCESSFUL";

	return info["interview_completed"].isBool() && info["interview_completed"].asBool();
}

void CBridge::onBridgeDevices(const string &payload)
{
	const Json::Value devices = ParseJson(payload);
	if (!devices.isArray())
		return;

	m_DeviceCatalog = Json::Value(Json::objectValue);
	for (const Json::Value &info : devices) {
		if (!info.isObject() || !isReady(info))
			continue;

		const string address = JsonString(info["ieee_address"]);
		if (!address.empty())
			m_DeviceCatalog[address] = info;

		const string name = JsonString(info["friendly_name"]);
		auto existing = m_DevicesByWbId.find(CWbDevice::MakeId(name));
		if (existing != m_DevicesByWbId.end() && m_Groups.count(existing->second->name()))
			removeGroup(existing->second->name());
		if (CZigbeeDevice *device = findDevice(name))
			updateDeviceTitle(device->wbDevice(), EntityTitle(m_DeviceTitles, address, name));
		else
			addDevice(info);
	}
	syncGroups();
}

void CBridge::onBridgeGroups(const string &payload)
{
	Json::Value groups = ParseJson(payload);
	if (!groups.isArray())
		return;

	for (const Json::Value &group : groups) {
		if (!group.isObject() || !group["id"].isUInt() || !group["friendly_name"].isString() ||
			group["friendly_name"].asString().empty() || !group["members"].isArray())
			return;
	}

	m_GroupCatalog = std::move(groups);
	syncGroups();
}

// Only expose a shared property when its meaning and input format agree.
static bool MergeGroupExpose(CExpose &combined, const CExpose &member)
{
	if (combined.type != member.type || combined.unit != member.unit ||
		combined.jsonOn != member.jsonOn || combined.jsonOff != member.jsonOff)
		return false;

	combined.access |= member.access;
	if (member.hasMin) {
		combined.valueMin = combined.hasMin ? max(combined.valueMin, member.valueMin) : member.valueMin;
		combined.hasMin = true;
	}
	if (member.hasMax) {
		combined.valueMax = combined.hasMax ? min(combined.valueMax, member.valueMax) : member.valueMax;
		combined.hasMax = true;
	}
	if (combined.valueStep != member.valueStep)
		combined.valueStep = 0;
	if (!member.values.empty()) {
		if (combined.values.empty()) {
			combined.values = member.values;
		}
		else {
			auto unsupported = [&](const Json::Value &value) {
				return find(member.values.begin(), member.values.end(), value) == member.values.end();
			};
			combined.values.erase(remove_if(combined.values.begin(), combined.values.end(), unsupported), combined.values.end());
			if (combined.values.empty())
				return false;
		}
	}
	return !combined.hasMin || !combined.hasMax || combined.valueMin <= combined.valueMax;
}

static void AddGroupScenes(const Json::Value &scenes, CExposeMap &exposes)
{
	if (!scenes.isArray())
		return;

	CExpose recall;
	recall.name = "scene_recall";
	recall.type = "enum";
	recall.access = CExpose::AccessSet;
	for (const Json::Value &scene : scenes) {
		if (!scene.isObject() || !scene["id"].isUInt() || scene["id"].asUInt() > 255)
			continue;

		const Json::Value &id = scene["id"];
		const string key = JsonString(id);
		const string name = scene["name"].isString() ? scene["name"].asString() : "";
		if (recall.valueTitles.emplace(key, name.empty() ? "Scene " + key : name).second)
			recall.values.push_back(id);
	}
	if (!recall.values.empty())
		exposes[recall.name] = std::move(recall);
}

static CExposeMap GroupExposes(const Json::Value &group, const Json::Value &devices, const string_vector &actionFields)
{
	CExposeMap exposes;
	set<string> conflicts;
	for (const Json::Value &member : group["members"]) {
		if (!member.isObject() || !member["ieee_address"].isString() || !member["endpoint"].isUInt())
			continue;

		const Json::Value &device = devices[member["ieee_address"].asString()];
		const Json::Value &endpoints = device["endpoints"];
		const string endpointId = JsonString(member["endpoint"]);
		const Json::Value &endpoint = endpoints.isObject() ? endpoints[endpointId] : Json::Value::nullSingleton();
		const string endpointName = JsonString(endpoint["name"]);

		CExposeMap memberExposes;
		ParseGroupMemberExposes(device["definition"]["exposes"],
			endpointName.empty() ? endpointId : endpointName, memberExposes);
		for (const auto &entry : memberExposes) {
			if (conflicts.count(entry.first) || entry.first == CZigbeeDevice::LAST_SEEN ||
				find(actionFields.begin(), actionFields.end(), entry.first) != actionFields.end())
				continue;

			auto inserted = exposes.emplace(entry);
			if (!inserted.second && !MergeGroupExpose(inserted.first->second, entry.second)) {
				exposes.erase(inserted.first);
				conflicts.insert(entry.first);
			}
		}
	}
	AddGroupScenes(group["scenes"], exposes);
	for (auto &entry : exposes)
		sort(entry.second.values.begin(), entry.second.values.end());
	return exposes;
}

void CBridge::syncGroups()
{
	if (m_DeviceCatalog.isNull() || m_GroupCatalog.isNull())
		return;

	map<string, CGroup> discovered;
	for (const Json::Value &info : m_GroupCatalog) {
		const Json::UInt id = info["id"].asUInt();
		if (id == 901) // Zigbee2MQTT's internal default bind group
			continue;

		CGroup &group = discovered[info["friendly_name"].asString()];
		group.id = id;
		group.exposes = GroupExposes(info, m_DeviceCatalog, m_Settings.actionFields);
	}

	for (auto current = m_Groups.begin(); current != m_Groups.end();) {
		auto next = discovered.find(current->first);
		auto previous = current++;
		if (next == discovered.end() || next->second.id != previous->second.id)
			removeGroup(previous->first);
	}

	for (auto &entry : discovered) {
		const string &name = entry.first;
		CGroup &group = entry.second;
		const auto previous = m_Groups.find(name);
		const bool newGroup = previous == m_Groups.end();
		const string wbId = CWbDevice::MakeId(name);
		auto owner = m_DriversOnBroker.find(wbId);
		if (owner != m_DriversOnBroker.end() &&
			(!owner->second.fromMeta.empty() || !owner->second.fromTopic.empty()) && !isOwnDevice(owner->second)) {
			if (previous != m_Groups.end())
				removeGroup(name);
			continue;
		}
		if (previous != m_Groups.end() && previous->second.exposes == group.exposes)
			continue;

		unique_ptr<CZigbeeDevice> device(new CZigbeeDevice(name, group.exposes, NULL, {}, true));
		device->wbDevice().setTitle(EntityTitle(m_GroupTitles, to_string(group.id), name));
		if (previous != m_Groups.end()) {
			group.state = std::move(previous->second.state);
			if (group.state.isObject()) {
				for (const string &property : group.state.getMemberNames()) {
					if (!group.exposes.count(property))
						group.state.removeMember(property);
				}
				device->applyState(group.state, "", 0);
			}

			set<string> keepTopics;
			CMqttMessages messages;
			device->wbDevice().describe(messages);
			for (const CMqttMessage &message : messages)
				keepTopics.insert(message.topic);
			removeGroup(name, keepTopics);
		}

		if (addDevice(std::move(device))) {
			if (newGroup) {
				// Remove the control retained by older versions for this group.
				const string topic = "/devices/" + wbId + "/controls/" + CZigbeeDevice::LAST_SEEN;
				for (const char *suffix : {"", "/meta/type", "/meta/readonly", "/meta/order", "/meta"})
					m_Transport->publish(topic + suffix, "", true);
			}
			m_Groups.emplace(name, std::move(group));
			auto pending = m_PendingGroupStates.find(name);
			if (pending != m_PendingGroupStates.end())
				onMessage(m_Settings.baseTopic + "/" + name, pending->second, true);
		}
	}
	m_PendingGroupStates.clear();
}

void CBridge::removeGroup(string name, const set<string> &keepTopics)
{
	CWbDevice &device = m_Devices.at(name)->wbDevice();
	const string &wbId = device.id();
	m_Transport->unsubscribe(ControlCommandFilter(wbId));

	auto owner = m_DriversOnBroker.find(wbId);
	if (owner == m_DriversOnBroker.end() || isOwnDevice(owner->second) ||
		(owner->second.fromMeta.empty() && owner->second.fromTopic.empty())) {
		CMqttMessages messages;
		device.describe(messages);
		for (const CMqttMessage &message : messages) {
			if (message.retain && !keepTopics.count(message.topic))
				m_Transport->publish(message.topic, "", true);
		}
	}

	m_DevicesByWbId.erase(wbId);
	m_Devices.erase(name);
	m_Groups.erase(name);
}

void CBridge::addDevice(const Json::Value &info)
{
	string name = JsonString(info["friendly_name"]);
	string modelId = JsonString(info["model_id"]);
	m_Log->Printf(5, "Device %s(%s, '%s')", name.c_str(), JsonString(info["type"]).c_str(), modelId.c_str());

	CExposeMap exposes;
	ParseExposes(info["definition"]["exposes"], exposes);
	unique_ptr<CZigbeeDevice> device(
		new CZigbeeDevice(name, exposes, m_Settings.findModel(modelId), m_Settings.actionFields));
	device->wbDevice().setTitle(EntityTitle(m_DeviceTitles, JsonString(info["ieee_address"]), name));
	addDevice(std::move(device));
}

bool CBridge::addDevice(unique_ptr<CZigbeeDevice> device)
{
	const string &wbId = device->wbDevice().id();
	if (wbId == m_BridgeDevice.id() || m_DevicesByWbId.count(wbId)) {
		m_Log->Printf(1, "Device %s skipped: /devices/%s is already taken", device->name().c_str(), wbId.c_str());
		return false;
	}

	publishDevice(device->wbDevice());
	subscribeToCommands(device->wbDevice());
	m_DevicesByWbId[wbId] = device.get();
	const string name = device->name();
	m_Devices[name] = std::move(device);
	return true;
}

void CBridge::onDeviceState(const string &name, const string &payload, bool retained)
{
	if (payload.empty())
		return;

	CZigbeeDevice *device = findDevice(name);
	if (!device) {
		if (retained && (m_DeviceCatalog.isNull() || m_GroupCatalog.isNull()))
			m_PendingGroupStates[name] = payload;
		return;
	}

	const Json::Value state = ParseJson(payload);
	auto group = m_Groups.find(name);
	const long long now = m_Clock();
	if (group != m_Groups.end()) {
		if (!state.isObject())
			return;
		for (const string &property : state.getMemberNames()) {
			const Json::Value &value = state[property];
			if (property != "last_seen" && !value.isArray() && !value.isObject())
				group->second.state[property] = value;
		}
	}

	if (device->applyState(state, payload, now))
		publishDevice(device->wbDevice());

	publishChanges();
}

void CBridge::onControlCommand(const string &wbDevice, const string &control, const string &payload, bool retained)
{
	if (wbDevice == m_BridgeDevice.id()) {
		if (control == REFRESH)
			refresh();
		else if (control == "permit_join" && !retained && (payload == "0" || payload == "1")) {
			m_Transport->publish(m_Settings.baseTopic + "/bridge/request/permit_join",
				payload == "1" ? "{\"time\":254}" : "{\"time\":0}", false);
		}
		return;
	}

	map<string, CZigbeeDevice*>::const_iterator i = m_DevicesByWbId.find(wbDevice);
	if (i == m_DevicesByWbId.end()) {
		m_Log->Printf(3, "Command for unknown device %s", wbDevice.c_str());
		return;
	}

	if (retained && m_Groups.count(i->second->name()))
		return;

	string request;
	if (!i->second->buildSetPayload(control, payload, request)) {
		m_Log->Printf(3, "Rejected command for control %s/%s", wbDevice.c_str(), control.c_str());
		return;
	}

	m_Transport->publish(ZigbeeSetTopic(m_Settings.baseTopic, i->second->name()), request, false);
}

void CBridge::subscribeToCommands(const CWbDevice &device)
{
	string filter = ControlCommandFilter(device.id());
	m_Log->Printf(5, "subscribe to %s", filter.c_str());
	m_Transport->subscribe(filter);
}

void CBridge::updateDeviceTitle(CWbDevice &device, const string &title)
{
	if (device.title() == title)
		return;

	device.setTitle(title);
	CMqttMessages messages;
	device.describeDevice(messages);
	publish(messages);
}

// Publishes the whole device: metadata and current values of all controls.
void CBridge::publishDevice(CWbDevice &device)
{
	CMqttMessages messages;
	device.describe(messages);
	publish(messages);
}

// Publishes the values changed since the previous call.
void CBridge::publishChanges()
{
	CMqttMessages messages;
	for_each_const(CDevices, m_Devices, device)
		device->second->wbDevice().collectChanges(messages);

	m_BridgeDevice.collectChanges(messages);
	publish(messages);
}

void CBridge::publish(const CMqttMessages &messages)
{
	for_each_const(CMqttMessages, messages, i) {
		m_Transport->publish(i->topic, i->payload, i->retain);
		m_Log->Printf(5, "publish %s=%s", i->topic.c_str(), i->payload.c_str());
	}
}

// Driver name from the JSON metadata of a device; empty when there is none.
static string DriverFromMeta(const string &payload)
{
	if (payload.empty())
		return "";

	try
	{
		Json::Value meta = ParseJson(payload);
		return meta.isObject() ? JsonString(meta["driver"]) : "";
	}
	catch (CHaException &)
	{
		return "";
	}
}

// Remembers the drivers of the devices on the broker, to know which of them
// were published by this service - including the ones left by its previous runs.
void CBridge::trackDriver(const CTopic &topic, const string &payload)
{
	if (topic.kind == CTopic::DeviceMeta)
		m_DriversOnBroker[topic.device].fromMeta = DriverFromMeta(payload);
	else if (topic.kind == CTopic::DeviceDriver)
		m_DriversOnBroker[topic.device].fromTopic = payload;
}

// The JSON metadata is what the conventions define, so it wins; the subtopic is
// the only source for devices published by the versions that did not write JSON.
bool CBridge::isOwnDevice(const CDriverInfo &driver) const
{
	const string &name = driver.fromMeta.empty() ? driver.fromTopic : driver.fromMeta;
	return name == CWbDevice::DriverName();
}

void CBridge::refresh()
{
	if (m_Refreshing)
		return;

	m_Log->Printf(1, "Refresh: removing all %s devices", CWbDevice::DriverName());
	m_Refreshing = true;

	m_CleaningDevices.clear();
	m_CleaningDevices.insert(m_BridgeDevice.id());
	for (map<string, CDriverInfo>::const_iterator i = m_DriversOnBroker.begin(); i != m_DriversOnBroker.end(); i++) {
		if (isOwnDevice(i->second))
			m_CleaningDevices.insert(i->first);
	}
	for_each_const(CDevices, m_Devices, device) {
		const string &wbId = device->second->wbDevice().id();
		m_CleaningDevices.insert(wbId);
		m_Transport->unsubscribe(ControlCommandFilter(wbId));
	}

	m_DevicesByWbId.clear();
	m_Devices.clear();
	m_Groups.clear();
	m_DeviceCatalog = Json::Value();
	m_GroupCatalog = Json::Value();
	m_PendingGroupStates.clear();
	beginCleanup();
}

// A retained topic is removed by publishing an empty retained message to it, but
// first the topics have to be found: subscribing to a device makes the broker send
// everything it stores for it. MQTT does not tell when that list ends, so a marker
// is published right after the subscriptions; the broker handles the requests of
// one client in order, therefore the marker comes back after the last stored message.
void CBridge::beginCleanup()
{
	for_each_const(set<string>, m_CleaningDevices, device)
		m_Transport->subscribe(DeviceFilter(*device));

	char token[64];
	snprintf(token, sizeof(token), "%lld-%d", m_Clock(), ++m_SyncCounter);
	m_SyncToken = token;
	m_Transport->publish(SYNC_TOPIC, m_SyncToken, false);
}

void CBridge::cleanUp(const string &topic, const string &payload, bool retained)
{
	// Only stored messages are removed; an empty payload is the echo of a removal.
	if (!retained || payload.empty() || !m_CleaningDevices.count(WbDeviceOf(topic)))
		return;

	m_Log->Printf(5, "remove %s", topic.c_str());
	m_Transport->publish(topic, "", true);
}

void CBridge::finishCleanup()
{
	for_each_const(set<string>, m_CleaningDevices, device)
		m_Transport->unsubscribe(DeviceFilter(*device));

	m_Log->Printf(1, "Refresh: %d devices removed, creating them anew", (int)m_CleaningDevices.size());
	m_CleaningDevices.clear();
	m_Refreshing = false;

	publishDevice(m_BridgeDevice);
	subscribeToZigbee();
}
