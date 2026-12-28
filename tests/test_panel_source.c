#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../native/panel_source.h"

static char trace[16];
static unsigned n;
static bool network_ack, bluetooth_readback, output_ok;
static void record(char c) { trace[n++] = c; trace[n] = 0; }
static bool stop_network(void) { record('S'); return network_ack; }
static void stop_local(void) { record('L'); }
static bool gate_bluetooth(bool enabled) {
    record(enabled ? 'B' : 'b'); return bluetooth_readback;
}
static bool select_output(bool aux) { record(aux ? 'A' : 'D'); return output_ok; }
static const panel_source_ops ops = {stop_network, stop_local, gate_bluetooth, select_output};
static void reset(void) {
    n=0; trace[0]=0; network_ack=bluetooth_readback=output_ok=true;
}
int main(void)
{
    reset();
    assert(panel_source_prepare(PANEL_SOURCE_BLUETOOTH,&ops)==PANEL_SOURCE_READY);
    assert(!strcmp(trace,"SLDB"));
    reset(); network_ack=false;
    assert(panel_source_prepare(PANEL_SOURCE_BLUETOOTH,&ops)==PANEL_SOURCE_STOP_FAILED);
    assert(!strcmp(trace,"S")); /* never enable Bluetooth until stop is confirmed */
    reset(); bluetooth_readback=false;
    assert(panel_source_prepare(PANEL_SOURCE_NETWORK,&ops)==PANEL_SOURCE_BT_FAILED);
    assert(!strcmp(trace,"b")); /* no start on failed Bluetooth power readback */
    reset(); output_ok=false;
    assert(panel_source_prepare(PANEL_SOURCE_BLUETOOTH,&ops)==PANEL_SOURCE_OUTPUT_FAILED);
    assert(!strcmp(trace,"SLD"));
    reset();
    assert(panel_source_prepare(PANEL_SOURCE_NETWORK,&ops)==PANEL_SOURCE_READY);
    assert(!strcmp(trace,"bLD"));
    reset();
    assert(panel_source_prepare(PANEL_SOURCE_LOCAL,&ops)==PANEL_SOURCE_READY);
    assert(!strcmp(trace,"bSD"));
    reset();
    assert(panel_source_prepare(PANEL_SOURCE_AUX,&ops)==PANEL_SOURCE_READY);
    assert(!strcmp(trace,"bSLA"));
    puts("Exclusive source handoff mock passed");
}
