import socket, subprocess, tempfile, pathlib, threading, time
root = pathlib.Path.cwd(); td = tempfile.TemporaryDirectory(prefix='pwt-', dir='/tmp'); path = pathlib.Path(td.name); server = socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM); server.bind(str(path/'wpa')); server.settimeout(.2)
networks={0: ('Home',False), 1:('SavedOff',True), 2:('SavedOn',False)}; current=0; seen=[]; failed=False; save_failed=False; stop=False; error=None

def run():
 global current,error
 try:
  while not stop:
   try: cmd, addr = server.recvfrom(1024)
   except TimeoutError: continue
   cmd=cmd.decode(); seen.append(cmd); words=cmd.split(); result='OK\n'
   if cmd=='STATUS':
    result= 'wpa_state=SCANNING\n' if current is None else f'wpa_state=COMPLETED\nid={current}\nssid={networks[current][0]}\nip_address=192.0.2.1\n'
   elif cmd=='LIST_NETWORKS':
    result='network id / ssid / bssid / flags\n'+''.join(f'{i}\t{s}\tany\t'+('[CURRENT]' if i==current else '[DISABLED]' if disabled else '')+'\n' for i,(s,disabled) in networks.items())
   elif cmd=='SCAN': server.sendto(b'<3>CTRL-EVENT-SCAN-RESULTS',addr)
   elif cmd=='SCAN_RESULTS': result='bssid / frequency / signal level / flags / ssid\n00:00:00:00:00:01\t2437\t-80\t[WPA2-PSK-CCMP][ESS]\tTest\n00:00:00:00:00:02\t2437\t-38\t[WPA2-PSK-CCMP][ESS]\tTest\n00:00:00:00:00:03\t2412\t-55\t[ESS]\tOpen\n00:00:00:00:00:04\t2412\t-42\t[WPA2-EAP-CCMP][ESS]\tCorp\n00:00:00:00:00:05\t2412\t-45\t[ESS]\tHome\n'
   elif cmd=='ADD_NETWORK':
    i=max(networks)+1; networks[i]=('',True); result=f'{i}\n'
   elif words[0]=='SET_NETWORK':
    if words[2]=='ssid': i=int(words[1]); networks[i]=(bytes.fromhex(words[3]).decode(),True)
   elif words[0]=='SELECT_NETWORK':
    i=int(words[1]); current=None if failed and i>=3 else i; networks.update({j:(s,j!=i) for j,(s,d) in networks.items()})
   elif words[0]=='ENABLE_NETWORK':
    assert words[2]=='no-connect'; i=int(words[1]); networks[i]=(networks[i][0],False)
   elif words[0]=='DISABLE_NETWORK':
    i=int(words[1]); networks[i]=(networks[i][0],True)
   elif words[0]=='REMOVE_NETWORK':
    i=int(words[1]); del networks[i]
    if i==current: current=None
   elif cmd=='REASSOCIATE': pass
   elif cmd=='RECONNECT': current=0 if 0 in networks else None
   elif cmd=='DISCONNECT': current=None
   elif cmd=='SAVE_CONFIG': result='FAIL\n' if save_failed else 'OK\n'
   elif cmd not in ('ATTACH','DETACH'): raise ValueError(cmd)
   server.sendto(result.encode(),addr)
 except Exception as exc: error=exc

thread=threading.Thread(target=run, daemon=True); thread.start()
(path/'test.c').write_text(r'''
#include "panel_wifi.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static void done(void) {
 for(int i=0;i<2000;i++){ if(panel_wifi_poll()) return; usleep(10000); }
 assert(0);
}
int main(int argc, char **argv) {
 (void)argc;
 assert(panel_wifi_scan()); done(); assert(panel_wifi_get_status()->connected);
 assert(panel_wifi_count()==4); assert(panel_wifi_saved_count()==3);
 assert(!strcmp(panel_wifi_get_network(0)->ssid,"Test")); assert(panel_wifi_get_network(0)->signal_dbm==-38);
 assert(panel_wifi_get_network(0)->security==PANEL_WIFI_PSK);
 assert(panel_wifi_get_network(1)->security==PANEL_WIFI_UNSUPPORTED);
 assert(panel_wifi_get_network(2)->saved_id==0);
 if (!strcmp(argv[1], "hidden")) {
   assert(panel_wifi_connect_hidden("Hidden test", "1234567890123456789012345678901234567890123456789012345678901234")); done();
 } else if (!strcmp(argv[1], "reconnect")) {
   assert(panel_wifi_reconnect()); done(); assert(panel_wifi_get_status()->connected);
   panel_wifi_close(); return 0;
 } else if (!strcmp(argv[1], "forget") || !strcmp(argv[1], "forget-save-fail")) {
   assert(panel_wifi_forget(2)); done(); assert(panel_wifi_saved_count()==2);
   if (!strcmp(argv[1], "forget-save-fail")) assert(strstr(panel_wifi_message(),"写入失败"));
   panel_wifi_close(); return 0;
 } else if (!strcmp(argv[1], "forget-current")) {
   assert(panel_wifi_forget(0)); done(); assert(panel_wifi_saved_count()==2); assert(!panel_wifi_get_status()->connected);
   panel_wifi_close(); return 0;
 } else { assert(panel_wifi_connect(0,"1234567890123456789012345678901234567890123456789012345678901234")); done(); }
 printf("%s; current ID=%d\n",panel_wifi_message(),panel_wifi_get_status()->id);
 assert(panel_wifi_get_status()->connected);
 assert(panel_wifi_get_status()->id==3 || panel_wifi_get_status()->id==0);
 panel_wifi_close(); return 0;
}
''')
cmd=['cc','-D_DARWIN_C_SOURCE',f'-DCTRL_PATH="{path}/wpa"',f'-DLOCK_PATH="{path}/lock"','-DCONNECT_TIMEOUT=1','-std=c11','-Wall','-Wextra','-Werror','-I',str(root/'native'),str(path/'test.c'),str(root/'native/panel_wifi.c'),'-o',str(path/'test')]; subprocess.run(cmd,check=True)
subprocess.run([str(path/'test'), 'join'],check=True); assert error is None; assert current==3 and networks[0][1] is False and networks[1][1] is True and networks[2][1] is False and 'SAVE_CONFIG' in seen
print('Success: scan, saved profiles, association and preserving old enabled/disabled states.')
failed=True; networks.pop(3); current=0; seen.clear()
subprocess.run([str(path/'test'), 'join'],check=True); assert error is None; assert current==0 and set(networks)=={0,1,2} and networks[1][1] is True and networks[2][1] is False and 'SAVE_CONFIG' not in seen
print('Failure: new profile removed, old connection and flags restored without saving failed changes.')
failed=False; current=0; seen.clear()
subprocess.run([str(path/'test'), 'hidden'],check=True); assert error is None; assert current==3 and networks[3][0]=='Hidden test' and 'SET_NETWORK 3 scan_ssid 1' in seen and 'SAVE_CONFIG' in seen
print('Success: manually joined hidden network using exact hex SSID and active scan.')
networks.pop(3); current=0; seen.clear(); failed=True
subprocess.run([str(path/'test'), 'hidden'],check=True); assert error is None; assert current==0 and set(networks)=={0,1,2} and 'SAVE_CONFIG' not in seen
print('Failure: hidden network association timeout rolls back old config.')
failed=False; seen.clear()
subprocess.run([str(path/'test'), 'reconnect'],check=True); assert error is None; assert current==0 and 'REASSOCIATE' in seen and 'SAVE_CONFIG' not in seen
print('Success: reassociated without altering saved configurations.')
seen.clear(); subprocess.run([str(path/'test'), 'forget'],check=True); assert error is None; assert current==0 and set(networks)=={0,1} and 'REMOVE_NETWORK 2' in seen and 'SAVE_CONFIG' in seen
print('Success: forgotten single inactive profile and persisted configuration.')
networks[2]=('SavedOn',False); save_failed=True; seen.clear(); subprocess.run([str(path/'test'), 'forget-save-fail'],check=True); assert error is None; assert current==0 and set(networks)=={0,1} and 'SAVE_CONFIG' in seen
print('Failure: unsuccessful persistence is reported honestly, no unrelated changes.')
networks[2]=('SavedOn',False); save_failed=False; seen.clear(); subprocess.run([str(path/'test'), 'forget-current'],check=True); assert error is None; assert current is None and set(networks)=={1,2} and 'REMOVE_NETWORK 0' in seen and 'SAVE_CONFIG' in seen
print('Success: explicit current-profile removal and no unrelated profile changes.')
stop=True; thread.join(); server.close()
