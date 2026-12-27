package main

import (
	"testing"

	"github.com/godbus/dbus/v5"
)

func TestAgentRejectsOutOfScopeRequests(t *testing.T) {
	a := agent{owner: ":1.5"}
	phone := dbus.ObjectPath("/org/bluez/hci0/dev_00_00_00_00_00_00")
	if !validDevice(phone) || !audioService("0000110B-0000-1000-8000-00805F9B34FB") {
		t.Fatal("expected audio on the panel adapter to be in scope")
	}
	if a.RequestAuthorization(":1.8", phone) == nil ||
		a.RequestAuthorization(":1.5", phone+"/player0") == nil ||
		a.AuthorizeService(":1.5", phone, "00001124-0000-1000-8000-00805f9b34fb") == nil {
		t.Fatal("unexpected authorization")
	}
}
