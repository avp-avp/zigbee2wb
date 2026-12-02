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
	if (m_Refreshing)
		m_CleanupTopics.clear();
	else {
		cancelCleanup();
		m_CleaningDevices = m_RemovedGroupIds;
	}
	m_DriversOnBroker.clear();
	m_Transport->subscribe(SYNC_TOPIC);
	m_Transport->subscribe(DeviceDriverFilter());
	m_Transport->subscribe(DeviceMetaFilter());
	subscribeToCommands(m_BridgeDevice);

	if (m_Refreshing) {
		// The connection was lost in the middle of a refresh: start it over.
		beginCleanup();
		return;
	}

	m_InventoryToken = sendSync();
	m_ReconcileGroups = true;
	m_AwaitingRouteValidation = !m_Devices.empty();
	m_HaveDeviceCatalog = false;
	m_GroupCatalog = Json::Value();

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
		if (!m_InventoryToken.empty() && payload == m_InventoryToken) {
			m_InventoryToken.clear();
			// A physical device can overwrite its predecessor's group marker
			// while we wait for the Zigbee2MQTT catalogs.
			for (const auto &owner : m_DriversOnBroker) {
				if (owner.first != m_BridgeDevice.id() && owner.second.group && isOwnDevice(owner.second))
					m_CleaningDevices.insert(owner.first);
			}
			syncGroups();
		}
		if (!m_SyncToken.empty() && payload == m_SyncToken)
			finishCleanup();
		return;
	}

	CTopic parsed = ParseTopic(m_Settings.baseTopic, topic);

	if (!m_SyncToken.empty() && retained && !payload.empty() && m_CleaningDevices.count(WbDeviceOf(topic)))
		m_CleanupTopics.insert(topic);

	if (m_Refreshing) {
		// Nothing is created until the broker is clean, see beginCleanup().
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
	case CTopic::DeviceState:    onDeviceState(parsed.device, payload); break;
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

	Json::Value catalog(Json::objectValue);
	set<string> names;
	bool complete = true;
	for (const Json::Value &info : devices) {
		if (!info.isObject() || !info["friendly_name"].isString()) {
			complete = false;
			continue;
		}
		const string name = info["friendly_name"].asString();
		const string address = JsonString(info["ieee_address"]);
		if (!name.empty() && (!address.empty() || m_PhysicalNames.count(name)))
			names.insert(name);
		if (!address.empty()) {
			if (isReady(info)) {
				catalog[address] = info;
			}
			else if (m_DeviceCatalog.isMember(address)) {
				// A repeated interview may omit the last working definition.
				catalog[address] = m_DeviceCatalog[address];
				catalog[address]["friendly_name"] = name;
			}
		}
	}

	// Only a complete snapshot can prove that a device was removed or renamed.
	if (complete) {
		for (const string &name : m_PhysicalNames) {
			if (!names.count(name) && findDevice(name) && !m_Groups.count(name))
				removeDevice(name);
		}
		m_PhysicalNames = std::move(names);
		m_DeviceCatalog = std::move(catalog);
		m_HaveDeviceCatalog = true;
	}

	for (const Json::Value &info : devices) {
		if (!info.isObject() || !isReady(info))
			continue;

		const string address = JsonString(info["ieee_address"]);
		const string name = JsonString(info["friendly_name"]);
		auto existing = m_DevicesByWbId.find(CWbDevice::MakeId(name));
		if (existing != m_DevicesByWbId.end() && m_Groups.count(existing->second->name()))
			removeDevice(existing->second->name());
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

// Zigbee2MQTT advertises member access, but no group access flags. Only
// enable standard commands whose converters accept a group destination.
static bool SupportsGroupSet(const CExpose &expose)
{
	if (expose.name == "state")
		return (expose.type == "binary" && expose.jsonOn == "ON" && expose.jsonOff == "OFF") ||
			(expose.type == "enum" && find(expose.values.begin(), expose.values.end(), Json::Value("OPEN")) != expose.values.end() &&
				find(expose.values.begin(), expose.values.end(), Json::Value("CLOSE")) != expose.values.end());

	return expose.type == "numeric" && (expose.name == "brightness" ||
		expose.name == "color_temp" || expose.name == "position");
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

			CExpose expose = entry.second;
			if (!SupportsGroupSet(expose))
				expose.access &= ~CExpose::AccessSet;
			if (!expose.isSettable() && !expose.isPublished())
				continue;

			auto inserted = exposes.emplace(entry.first, expose);
			if (!inserted.second && !MergeGroupExpose(inserted.first->second, expose)) {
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
	if (!m_HaveDeviceCatalog || m_GroupCatalog.isNull() || !m_InventoryToken.empty())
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

	const bool reconcile = m_ReconcileGroups;
	if (reconcile)
		reconcileGroups(discovered);

	for (auto current = m_Groups.begin(); current != m_Groups.end();) {
		auto next = discovered.find(current->first);
		auto previous = current++;
		if (next == discovered.end() || next->second.id != previous->second.id)
			removeDevice(previous->first);
	}

	for (auto &entry : discovered) {
		const string &name = entry.first;
		CGroup &group = entry.second;
		const auto previous = m_Groups.find(name);
		const string wbId = CWbDevice::MakeId(name);
		if (isForeignDevice(wbId))
			continue;
		if (previous != m_Groups.end() && previous->second.exposes == group.exposes) {
			const auto owner = m_DriversOnBroker.find(wbId);
			if (reconcile && (owner == m_DriversOnBroker.end() || !owner->second.group))
				publishDevice(m_Devices.at(name)->wbDevice());
			continue;
		}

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

			removeDevice(name, true);
		}

		if (addDevice(std::move(device))) {
			m_Groups.emplace(name, std::move(group));
			auto pending = m_PendingGroupStates.find(name);
			if (pending != m_PendingGroupStates.end()) {
				onMessage(m_Settings.baseTopic + "/" + name, ToJson(pending->second), false);
				m_PendingGroupStates.erase(pending);
			}
		}
	}
	for (auto pending = m_PendingGroupStates.begin(); pending != m_PendingGroupStates.end();) {
		auto next = pending++;
		if (!discovered.count(next->first) || isForeignDevice(CWbDevice::MakeId(next->first)))
			m_PendingGroupStates.erase(next);
	}
	m_AwaitingRouteValidation = false;
}

void CBridge::removeDevice(string name, bool keepGroupValues)
{
	CWbDevice &device = m_Devices.at(name)->wbDevice();
	const string &wbId = device.id();
	m_Transport->unsubscribe(ControlCommandFilter(wbId));

	if (!isForeignDevice(wbId)) {
		if (m_Groups.count(name)) {
			if (!keepGroupValues)
				m_RemovedGroupIds.insert(wbId);
			m_CleaningDevices.insert(wbId);
			if (!m_ReconcileGroups) {
				// Replay again in case this group published controls after an
				// earlier scan had already started.
				m_Transport->subscribe(DeviceFilter(wbId));
				m_SyncToken = sendSync();
			}
		}
		else {
			CMqttMessages messages;
			device.describe(messages);
			for (const CMqttMessage &message : messages) {
				if (message.retain)
					m_Transport->publish(message.topic, "", true);
			}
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
	if (wbId == m_BridgeDevice.id() || m_DevicesByWbId.count(wbId) || isForeignDevice(wbId)) {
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

static void MergeGroupState(Json::Value &state, const Json::Value &report)
{
	for (const string &property : report.getMemberNames()) {
		const Json::Value &value = report[property];
		if (property != "last_seen" && !value.isArray() && !value.isObject())
			state[property] = value;
	}
}

bool CBridge::isCatalogGroup(const string &name) const
{
	return any_of(m_GroupCatalog.begin(), m_GroupCatalog.end(), [&](const Json::Value &group) {
		return group["id"].asUInt() != 901 && group["friendly_name"].asString() == name;
	});
}

void CBridge::onDeviceState(const string &name, const string &payload)
{
	if (payload.empty())
		return;

	CZigbeeDevice *device = findDevice(name);
	auto group = m_Groups.find(name);
	if (!device || (group == m_Groups.end() && isCatalogGroup(name))) {
		if ((m_GroupCatalog.isNull() || isCatalogGroup(name)) && !isForeignDevice(CWbDevice::MakeId(name))) {
			const Json::Value report = ParseJson(payload);
			if (report.isObject())
				MergeGroupState(m_PendingGroupStates[name], report);
		}
		return;
	}

	const Json::Value state = ParseJson(payload);
	if (group != m_Groups.end()) {
		if (!state.isObject())
			return;
		MergeGroupState(group->second.state, state);
	}

	if (device->applyState(state, payload, m_Clock()))
		publishDevice(device->wbDevice());

	publishChanges();
}

void CBridge::onControlCommand(const string &wbDevice, const string &control, const string &payload, bool retained)
{
	if (wbDevice == m_BridgeDevice.id()) {
		if (control == REFRESH && !retained)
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

	if (retained || m_AwaitingRouteValidation || isForeignDevice(wbDevice))
		return;

	const string &name = i->second->name();
	if (!m_Groups.count(name) && isCatalogGroup(name))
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

// Remembers the owners and group markers announced on the broker.
void CBridge::trackDriver(const CTopic &topic, const string &payload)
{
	if (topic.kind == CTopic::DeviceMeta) {
		CDriverInfo &driver = m_DriversOnBroker[topic.device];
		driver.fromMeta.clear();
		driver.group = false;
		try {
			const Json::Value meta = payload.empty() ? Json::Value() : ParseJson(payload);
			if (meta.isObject()) {
				driver.fromMeta = JsonString(meta["driver"]);
				driver.group = driver.fromMeta == CWbDevice::DriverName() && meta["zigbee_group"] == Json::Value(true);
			}
		}
		catch (CHaException &) {
			// Malformed metadata falls back to the legacy driver topic.
		}
	}
	else if (topic.kind == CTopic::DeviceDriver) {
		m_DriversOnBroker[topic.device].fromTopic = payload;
	}
	else {
		return;
	}

	const auto device = m_DevicesByWbId.find(topic.device);
	if (device != m_DevicesByWbId.end() && m_Groups.count(device->second->name()) && isForeignDevice(topic.device))
		removeDevice(device->second->name());
}

// The JSON metadata is what the conventions define, so it wins; the subtopic is
// the only source for devices published by the versions that did not write JSON.
bool CBridge::isOwnDevice(const CDriverInfo &driver) const
{
	const string &name = driver.fromMeta.empty() ? driver.fromTopic : driver.fromMeta;
	return name == CWbDevice::DriverName();
}

bool CBridge::isForeignDevice(const string &id) const
{
	const auto owner = m_DriversOnBroker.find(id);
	return owner != m_DriversOnBroker.end() &&
		(!owner->second.fromMeta.empty() || !owner->second.fromTopic.empty()) && !isOwnDevice(owner->second);
}

void CBridge::refresh()
{
	if (m_Refreshing)
		return;

	m_Log->Printf(1, "Refresh: removing all %s devices", CWbDevice::DriverName());
	m_Refreshing = true;

	cancelCleanup();
	m_RemovedGroupIds.clear();
	m_InventoryToken.clear();
	m_ReconcileGroups = false;
	m_AwaitingRouteValidation = false;
	if (!isForeignDevice(m_BridgeDevice.id()))
		m_CleaningDevices.insert(m_BridgeDevice.id());
	for (const auto &owner : m_DriversOnBroker) {
		if (isOwnDevice(owner.second))
			m_CleaningDevices.insert(owner.first);
	}
	for_each_const(CDevices, m_Devices, device) {
		const string &wbId = device->second->wbDevice().id();
		if (!isForeignDevice(wbId))
			m_CleaningDevices.insert(wbId);
		m_Transport->unsubscribe(ControlCommandFilter(wbId));
	}

	m_DevicesByWbId.clear();
	m_Devices.clear();
	m_Groups.clear();
	m_DeviceCatalog = Json::Value();
	m_PhysicalNames.clear();
	m_HaveDeviceCatalog = false;
	m_GroupCatalog = Json::Value();
	m_PendingGroupStates.clear();
	beginCleanup();
}

void CBridge::reconcileGroups(const map<string, CGroup> &discovered)
{
	m_ReconcileGroups = false;
	// Older groups have no marker. Reconcile their controls when their
	// current group name does not conflict with a physical or reserved device.
	for (const auto &entry : discovered) {
		const string id = CWbDevice::MakeId(entry.first);
		const auto device = m_DevicesByWbId.find(id);
		if (id == m_BridgeDevice.id() ||
			(device != m_DevicesByWbId.end() && !m_Groups.count(device->second->name())))
			continue;

		const auto owner = m_DriversOnBroker.find(id);
		if (owner != m_DriversOnBroker.end() && isOwnDevice(owner->second))
			m_CleaningDevices.insert(id);
	}
	if (!m_CleaningDevices.empty())
		beginCleanup();
}

string CBridge::sendSync()
{
	char token[64];
	snprintf(token, sizeof(token), "%lld-%d", m_Clock(), ++m_SyncCounter);
	m_Transport->publish(SYNC_TOPIC, token, false);
	return token;
}

// MQTT does not delimit retained replay. The marker follows the replay for
// these subscriptions and lets us check the owner before removing any topic.
void CBridge::beginCleanup()
{
	for (const string &id : m_CleaningDevices)
		m_Transport->subscribe(DeviceFilter(id));
	m_SyncToken = sendSync();
}

void CBridge::cancelCleanup()
{
	for (const string &id : m_CleaningDevices)
		m_Transport->unsubscribe(DeviceFilter(id));
	m_CleaningDevices.clear();
	m_CleanupTopics.clear();
	m_SyncToken.clear();
}

// A retained value or control metadata can identify a control before its first report.
static string RetainedControlOf(const string &topic, const string &id)
{
	const string prefix = "/devices/" + id + "/controls/";
	if (topic.compare(0, prefix.size(), prefix) != 0)
		return "";

	const size_t suffix = topic.find('/', prefix.size());
	if (suffix == string::npos)
		return topic.substr(prefix.size());
	if (topic.compare(suffix, string::npos, "/meta") == 0 || topic.compare(suffix, 6, "/meta/") == 0)
		return topic.substr(prefix.size(), suffix - prefix.size());

	return "";
}

void CBridge::finishCleanup()
{
	map<string, set<string>> keepTopics;
	if (!m_Refreshing) {
		set<string> updated;
		for (const string &topic : m_CleanupTopics) {
			const string id = WbDeviceOf(topic);
			if (m_RemovedGroupIds.count(id) || isForeignDevice(id))
				continue;

			const auto device = m_DevicesByWbId.find(id);
			if (device == m_DevicesByWbId.end() || !m_Groups.count(device->second->name()))
				continue;

			const string control = RetainedControlOf(topic, id);
			if (control.empty())
				continue;

			if (!device->second->wbDevice().hasControl(control) && device->second->createControl(control))
				updated.insert(id);
			if (device->second->wbDevice().hasControl(control))
				keepTopics[id].insert("/devices/" + id + "/controls/" + control);
		}

		for (const string &id : m_CleaningDevices) {
			const auto device = m_DevicesByWbId.find(id);
			if (device == m_DevicesByWbId.end() || isForeignDevice(id))
				continue;

			CMqttMessages messages;
			device->second->wbDevice().describe(messages);
			for (const CMqttMessage &message : messages)
				keepTopics[id].insert(message.topic);
			if (updated.count(id))
				publish(messages);
		}
	}

	for (const string &topic : m_CleanupTopics) {
		const string id = WbDeviceOf(topic);
		if (!isForeignDevice(id) && !keepTopics[id].count(topic))
			m_Transport->publish(topic, "", true);
	}

	cancelCleanup();
	m_RemovedGroupIds.clear();
	if (!m_Refreshing)
		return;

	m_Refreshing = false;
	if (!isForeignDevice(m_BridgeDevice.id()))
		publishDevice(m_BridgeDevice);
	subscribeToZigbee();
}
