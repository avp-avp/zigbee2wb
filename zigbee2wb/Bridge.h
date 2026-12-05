// The core of the service: translates zigbee2mqtt messages into Wiren Board
// devices and Wiren Board commands into zigbee2mqtt "set" requests.
// It knows nothing about the MQTT client library, see IMqttTransport.
#pragma once
#include "zigbee2wb.h"
#include "Settings.h"
#include "ZigbeeDevice.h"
#include "Topics.h"

class IMqttTransport
{
public:
	virtual ~IMqttTransport() {}
	virtual void publish(const string &topic, const string &payload, bool retain) = 0;
	virtual void subscribe(const string &topic) = 0;
	virtual void unsubscribe(const string &topic) = 0;
};

class CBridge
{
	typedef map<string, unique_ptr<CZigbeeDevice> > CDevices;

public:
	typedef long long (*ClockFunc)();   // milliseconds since the epoch

	CBridge(const CSettings &settings, IMqttTransport *transport, CLog *log);

	// Replaces the system clock, for tests.
	void setClock(ClockFunc clock) { m_Clock = clock; }

	// To be called every time the MQTT connection is established.
	void onConnect();
	// To be called for every received message; `retained` tells that the broker
	// sent a stored message in response to a subscription. Never throws.
	void onMessage(const string &topic, const string &payload, bool retained = false);

	// Removes from the broker every device published by this service (including
	// the ones left by previous runs) and creates the devices anew from what
	// zigbee2mqtt reports. Also started by the "refresh" button of /devices/zigbee.
	void refresh();
	bool isRefreshing() const { return m_Refreshing; }

	static const char *REFRESH;      // the button control of /devices/zigbee
	static const char *SYNC_TOPIC;   // service topic, see beginCleanup()

	// By zigbee2mqtt friendly name; NULL when there is no such device.
	CZigbeeDevice *findDevice(const string &name) const;
	size_t deviceCount() const { return m_Devices.size(); }

private:
	CSettings m_Settings;
	IMqttTransport *m_Transport;
	CLog *m_Log;
	ClockFunc m_Clock;
	CWbDevice m_BridgeDevice;   // state of zigbee2mqtt itself, /devices/zigbee
	CDevices m_Devices;         // by zigbee2mqtt friendly name
	map<string, CZigbeeDevice*> m_DevicesByWbId;

	// Group definitions name their members by IEEE address and endpoint.
	struct CGroup {
		Json::UInt id = 0;
		CExposeMap exposes;
		Json::Value state;
	};
	Json::Value m_DeviceCatalog; // ready member definitions keyed by IEEE address
	set<string> m_PhysicalNames; // catalog entries with an IEEE address, including devices being interviewed
	Json::Value m_GroupCatalog;
	string_map m_DeviceTitles; // Home Assistant name by IEEE address
	string_map m_GroupTitles;  // Home Assistant name by group ID
	map<string, CGroup> m_Groups; // registered groups by friendly name
	map<string, Json::Value> m_PendingGroupStates; // partial reports received before discovery
	bool m_ReconcileGroups = false;
	bool m_AwaitingRouteValidation = false;
	bool m_HaveDeviceCatalog = false;
	string m_InventoryToken;

	// Refresh state
	// Driver of a device on the broker as told by its JSON metadata and by the
	// legacy meta/driver subtopic; empty when not published.
	struct CDriverInfo { string fromMeta, fromTopic; bool group = false; };
	map<string, CDriverInfo> m_DriversOnBroker;
	set<string> m_CleaningDevices;
	set<string> m_RemovedGroupIds; // old values must not carry over to a replacement device
	set<string> m_CleanupTopics;       // retained topics collected before the marker
	bool m_Refreshing;
	string m_SyncToken;
	int m_SyncCounter;

	void dispatch(const string &topic, const string &payload, bool retained);
	void trackDriver(const CTopic &topic, const string &payload);
	// Whether the device on the broker was published by this service.
	bool isOwnDevice(const CDriverInfo &driver) const;
	bool isForeignDevice(const string &id) const;
	string sendSync();
	void beginCleanup();
	void cancelCleanup();
	void reconcileGroups(const map<string, CGroup> &discovered);
	void finishCleanup();
	void subscribeToZigbee();

	void onBridgeState(const string &payload);
	void onBridgeLogging(const string &payload);
	void onBridgeInfo(const string &payload);
	void onBridgeDevices(const string &payload);
	void onBridgeGroups(const string &payload);
	void syncGroups();
	void removeDevice(string name, bool keepGroupValues = false);
	bool isCatalogGroup(const string &name) const;
	void onDeviceState(const string &device, const string &payload);
	void onControlCommand(const string &wbDevice, const string &control, const string &payload, bool retained);

	static bool isReady(const Json::Value &info);
	void addDevice(const Json::Value &info);
	bool addDevice(unique_ptr<CZigbeeDevice> device);
	void subscribeToCommands(const CWbDevice &device);
	void updateDeviceTitle(CWbDevice &device, const string &title);
	void publishDevice(CWbDevice &device);
	void publishChanges();
	void publish(const CMqttMessages &messages);
};
