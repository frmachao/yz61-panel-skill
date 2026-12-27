package main

import (
	"context"
	"errors"
	"log"
	"os"
	"os/signal"
	"strings"
	"syscall"
	"time"

	"github.com/godbus/dbus/v5"
)

const (
	bluez       = "org.bluez"
	manager     = "org.bluez.AgentManager1."
	agentPath   = dbus.ObjectPath("/org/panel/AudioAgent")
	adapterPath = dbus.ObjectPath("/org/bluez/hci0")
	window      = "/tmp/panel-client/bt-pairing"
	ready       = "/tmp/panel-client/bt-agent.ready"
)

type agent struct {
	bus   *dbus.Conn
	owner string
}

func rejected() *dbus.Error {
	return dbus.NewError("org.bluez.Error.Rejected", nil)
}

func (a *agent) pairingAllowed(ctx context.Context) bool {
	if _, err := os.Stat(window); err != nil {
		return false
	}
	var props map[string]dbus.Variant
	err := a.bus.Object(a.owner, adapterPath).
		CallWithContext(ctx, "org.freedesktop.DBus.Properties.GetAll", 0, "org.bluez.Adapter1").
		Store(&props)
	return err == nil && props["Discoverable"].Value() == true && props["Pairable"].Value() == true
}

func validDevice(device dbus.ObjectPath) bool {
	return device.IsValid() && strings.HasPrefix(string(device), string(adapterPath)+"/dev_") &&
		strings.Count(string(device), "/") == 4
}

func (a *agent) RequestAuthorization(sender dbus.Sender, device dbus.ObjectPath) *dbus.Error {
	if string(sender) != a.owner || !validDevice(device) {
		return rejected()
	}
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	if !a.pairingAllowed(ctx) {
		return rejected()
	}
	return nil
}

func (a *agent) RequestConfirmation(sender dbus.Sender, device dbus.ObjectPath, _ uint32) *dbus.Error {
	return a.RequestAuthorization(sender, device)
}

func audioService(uuid string) bool {
	switch strings.ToLower(uuid) {
	case "0000110a-0000-1000-8000-00805f9b34fb", // A2DP source
		"0000110b-0000-1000-8000-00805f9b34fb", // A2DP sink
		"0000110d-0000-1000-8000-00805f9b34fb", // A2DP profile
		"0000110c-0000-1000-8000-00805f9b34fb", // AVRCP target
		"0000110e-0000-1000-8000-00805f9b34fb", // AVRCP profile
		"0000110f-0000-1000-8000-00805f9b34fb": // AVRCP controller
		return true
	default:
		return false
	}
}

func (a *agent) AuthorizeService(sender dbus.Sender, device dbus.ObjectPath, uuid string) *dbus.Error {
	if string(sender) != a.owner || !validDevice(device) || !audioService(uuid) {
		return rejected()
	}
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	var paired dbus.Variant
	err := a.bus.Object(a.owner, device).
		CallWithContext(ctx, "org.freedesktop.DBus.Properties.Get", 0, "org.bluez.Device1", "Paired").
		Store(&paired)
	if err != nil || (paired.Value() != true && !a.pairingAllowed(ctx)) {
		return rejected()
	}
	return nil
}

func (*agent) RequestPinCode(dbus.ObjectPath) (string, *dbus.Error) { return "", rejected() }
func (*agent) RequestPasskey(dbus.ObjectPath) (uint32, *dbus.Error) { return 0, rejected() }
func (*agent) DisplayPinCode(dbus.ObjectPath, string) *dbus.Error   { return rejected() }
func (*agent) DisplayPasskey(dbus.ObjectPath, uint32, uint16) *dbus.Error {
	return rejected()
}
func (*agent) Cancel() *dbus.Error  { return nil }
func (*agent) Release() *dbus.Error { return nil }

func serve(ctx context.Context) error {
	bus, err := dbus.ConnectSystemBus(dbus.WithContext(ctx))
	if err != nil {
		return err
	}
	defer bus.Close()
	signals := make(chan *dbus.Signal, 4)
	bus.Signal(signals)
	if err := bus.AddMatchSignal(
		dbus.WithMatchInterface("org.freedesktop.DBus"),
		dbus.WithMatchMember("NameOwnerChanged"),
		dbus.WithMatchArg(0, bluez),
	); err != nil {
		return err
	}
	setup, cancel := context.WithTimeout(ctx, 3*time.Second)
	defer cancel()
	var owner string
	err = bus.BusObject().CallWithContext(setup, "org.freedesktop.DBus.GetNameOwner", 0, bluez).Store(&owner)
	if err != nil {
		return err
	}
	if err := bus.Export(&agent{bus: bus, owner: owner}, agentPath, "org.bluez.Agent1"); err != nil {
		return err
	}
	object := bus.Object(owner, "/org/bluez")
	if err := object.CallWithContext(setup, manager+"RegisterAgent", 0, agentPath, "NoInputNoOutput").Err; err != nil {
		return err
	}
	if err := object.CallWithContext(setup, manager+"RequestDefaultAgent", 0, agentPath).Err; err != nil {
		return err
	}
	if err := os.WriteFile(ready, nil, 0600); err != nil {
		return err
	}
	defer os.Remove(ready)
	for {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-bus.Context().Done():
			return errors.New("system bus disconnected")
		case sig, ok := <-signals:
			if !ok {
				return errors.New("system bus disconnected")
			}
			if len(sig.Body) == 3 && sig.Body[1] == owner {
				return errors.New("BlueZ restarted")
			}
		}
	}
}

func main() {
	ctx, cancel := signal.NotifyContext(context.Background(), syscall.SIGTERM, syscall.SIGINT)
	defer cancel()
	for ctx.Err() == nil {
		if err := serve(ctx); err != nil && ctx.Err() == nil {
			// Error bodies may contain peer information.
			log.Print("Bluetooth agent unavailable, retrying")
		}
		select {
		case <-ctx.Done():
		case <-time.After(2 * time.Second):
		}
	}
}
