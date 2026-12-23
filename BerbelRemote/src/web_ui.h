// Optional local Web UI served at http://<ip>/ when ENABLE_WEB_UI is enabled.
// Based on derFrink/Berbel-Bridge-32 (web_ui.h), adapted for berbel-remote.
#pragma once

#include <pgmspace.h>

static const char INDEX_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="de"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Berbel Remote</title>
<style>
:root{--bg:#f4f5f7;--card:#fff;--fg:#1d2330;--mut:#6b7280;--line:#e2e5ea;--acc:#2563eb;--on:#16a34a;--blink:#f59e0b;--off:#c9ced6;--bad:#dc2626}
@media(prefers-color-scheme:dark){:root{--bg:#111418;--card:#1b2027;--fg:#e6e9ee;--mut:#9aa3af;--line:#2b323c;--acc:#60a5fa;--off:#3a424d}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:15px/1.4 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
main{max-width:760px;margin:0 auto;padding:16px 16px 52px}
h1{font-size:20px;margin:0 0 12px}h2{font-size:14px;margin:0 0 10px;color:var(--mut);font-weight:600;text-transform:uppercase;letter-spacing:.04em}
.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px;margin-bottom:12px}
.stat{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:8px}
.stat div{font-size:13px;color:var(--mut)}.stat b{display:block;font-size:15px;color:var(--fg)}
.ok{color:var(--on)!important}.bad{color:var(--bad)!important}.warn{color:var(--blink)!important}
.keys{display:grid;grid-template-columns:repeat(auto-fill,minmax(110px,1fr));gap:8px}
button{font:inherit;border:1px solid var(--line);background:var(--bg);color:var(--fg);border-radius:10px;padding:10px 12px;cursor:pointer;position:relative}
button:active{transform:scale(.97)}button:disabled{opacity:.45;cursor:not-allowed}
.key .dot{position:absolute;top:6px;right:6px;width:10px;height:10px;border-radius:50%;background:var(--off)}
.dot.on{background:var(--on)}.dot.blink{background:var(--blink);animation:b 1s steps(2) infinite}@keyframes b{50%{opacity:.2}}
.row{display:flex;flex-wrap:wrap;gap:8px;align-items:center}
input,select{font:inherit;padding:8px 10px;border:1px solid var(--line);border-radius:10px;background:var(--bg);color:var(--fg)}
input[type=number],#code{width:90px}
#msg{position:fixed;left:0;right:0;bottom:0;background:var(--card);border-top:1px solid var(--line);padding:6px 16px;margin:0;z-index:5;min-height:1.8em}
details>summary{cursor:pointer;font-weight:600;color:var(--mut);text-transform:uppercase;letter-spacing:.04em;font-size:14px}.card h3{font-size:13px;margin:14px 0 6px}
ol{margin:8px 0 0;padding-left:20px}pre{font:12px/1.35 ui-monospace,Consolas,monospace;overflow:auto;margin:6px 0 0}
#log{font:12px/1.35 ui-monospace,Consolas,monospace;height:260px;overflow:auto;white-space:pre-wrap;background:var(--bg);border-radius:8px;padding:8px;margin:0}
.mut{color:var(--mut);font-size:13px}
</style></head><body><main>
<h1>Berbel Remote <small class="mut" id="prof"></small></h1>
<div class="card"><h2>Status</h2><div class="stat" id="stat"></div></div>
<div class="card"><h2>Tasten</h2><div class="keys" id="keys"></div></div>
<div class="card" id="paircard" hidden><h2>Haube koppeln (BFB 5)</h2><div class="row">
<button onclick="if(confirm('Kopplungsmodus fuer die Haube starten (2 min)?'))post('/api/pairing')">Haube koppeln (2 min)</button>
<button onclick="if(confirm('Gespeicherte Hauben-Kopplung loeschen?'))post('/api/unpair')">Kopplung loeschen</button></div>
<ol class="mut"><li>Haube nach oben fahren, ESP32 nah an die Haube bringen.</li><li>"Haube koppeln" druecken und kurz warten. Koppelt die Haube nicht von selbst (moeglich, wenn ihre bisherige Fernbedienung weg ist), innerhalb der 2 min kurz stromlos machen und wieder einschalten.</li></ol></div>
<div class="card" id="fbcard" hidden><h2>Original-Fernbedienung</h2><div class="stat" id="fbstat"></div>
<div class="row" style="margin-top:10px">
<button onclick="post('/api/fb?pair=1')">FB koppeln (2 min)</button>
<button id="fbon" onclick="if(S&&S.fb)post('/api/fb?on='+(S.fb.on?0:1))">FB-Link ...</button>
<button onclick="if(confirm('Kopplung der Fernbedienung loeschen?'))post('/api/fb?unpair=1')">FB-Kopplung loeschen</button></div>
<ol class="mut"><li>Zuerst die Haube koppeln. Fernbedienung nah an den ESP32 halten (&lt; 1 m).</li><li>"FB koppeln" druecken und an der Fernbedienung "1" + "P" gleichzeitig &gt; 3 s halten.</li></ol></div>
<div class="card"><h2>Firmware-Update</h2><div class="row">
<input id="fw" type="file" accept=".bin" style="width:auto"><button onclick="upd()">Hochladen</button></div>
<p class="mut" id="fwmsg">Datei firmware.bin waehlen. Der ESP startet danach neu.</p></div>
<div class="card"><details><summary>Experte &amp; Log</summary>
<h3>Rohcode senden</h3><div class="row">
<input id="code" placeholder="3A" maxlength="2"><input id="hold" type="number" value="100" min="1" max="5000"> ms
<button onclick="raw()">Senden</button></div>
<div id="fbexp" hidden><h3>FB-Scan</h3><div class="row">
<select id="fbmode"><option value="0">Scan, dann Connect</option><option value="1">Direkt-Connect</option></select>
Fenster <input id="fbwin" type="number" min="3"> Intervall <input id="fbitvl" type="number" min="3"> ms
<button onclick="post(`/api/fb?mode=${$('fbmode').value}&win=${$('fbwin').value}&itvl=${$('fbitvl').value}`)">Setzen</button></div>
<pre id="wakes"></pre></div>
<h3>Log</h3><pre id="log"></pre></details></div>
<p id="msg" class="mut"></p>
</main><script>
const K5=[["Ein/Aus",0x66,-1],["Stufe 1",0x3A,0],["Stufe 2",0x3B,1],["Stufe 3",0x3C,2],["Power (P)",0x3D,3],
["Licht oben",0x4B,8],["Licht unten",0x4E,9],["Hoch",0x52,10],["Runter",0x51,11],
["Nachlauf",0x41,7],["Umluft",0x3F,5],["Sync",0x3E,4],["Multi",0x40,6]];
const K6=[["Ein/Aus",0x01,-1],["Stufe 1",0x02,-1],["Stufe 2",0x03,-1],["Stufe 3",0x04,-1],["Power (P)",0x05,-1],
["Licht oben",0x06,-1],["Licht unten",0x0A,-1],["Hoch",0x09,-1],["Runter",0x0D,-1],
["Nachlauf",0x0C,-1],["Umluft",0x08,-1],["Sync",0x07,-1],["Multi",0x0B,-1]];
const $=id=>document.getElementById(id);let S=null,seq=0,keysBuilt=null;
function buildKeys(is5){if(keysBuilt===is5)return;keysBuilt=is5;const list=is5?K5:K6;
$("keys").innerHTML=list.map(k=>`<button class="key" onclick="key(${k[1]})">${k[0]}${k[2]>=0?`<span class="dot" id="d${k[2]}"></span>`:""}</button>`).join("")}
function msg(t){$("msg").textContent=t}
async function post(u){try{const r=await fetch(u,{method:"POST",headers:{"X-Requested-With":"1"}});msg(await r.text())}catch(e){msg("ESP32 nicht erreichbar")}}
function key(c,h){post(`/api/key?c=${c.toString(16)}${h?`&hold=${h}`:""}`)}
function raw(){const c=parseInt($("code").value,16);if(!(c>=1&&c<=255)){msg("Code 01-FF eingeben");return}key(c,+$("hold").value||100)}
async function upd(){const f=$("fw").files[0];if(!f){$("fwmsg").textContent="Erst eine .bin-Datei waehlen";return}
if(!confirm("Firmware hochladen? Der ESP startet danach neu."))return;
const d=new FormData();d.append("fw",f,f.name);$("fwmsg").textContent="Laedt hoch...";
try{const r=await fetch("/api/update",{method:"POST",headers:{"X-Requested-With":"1"},body:d});$("fwmsg").textContent=await r.text()}
catch(e){$("fwmsg").textContent="Keine Antwort - ESP startet evtl. neu, Seite gleich neu laden"}}
const cls=(v,good)=>v?(good?"ok":"warn"):"bad";
function render(){if(!S)return;const s=S;$("prof").textContent=s.profile||"";buildKeys(!!s.is_bfb5);
$("paircard").hidden=!s.is_bfb5;
const c=[["Haube (BLE)",s.ble?"verbunden":"getrennt",cls(s.ble,1)],
["Luefter",s.fan,""],["Licht oben / unten",(s.light_up?"an":"aus")+" / "+(s.light_down?"an":"aus"),""],
["Nachlauf",s.nachlauf?"an":"aus",""],["Lift",s.lift||"-",""],
["MQTT",s.mqtt?"verbunden":"getrennt",cls(s.mqtt,1)],
["WLAN",s.wifi_rssi+" dBm, "+s.ip,""],["Laufzeit",Math.floor(s.uptime/60)+" min",""],
["Heap",Math.round(s.heap/1024)+" kB",""]];
if(s.is_bfb5){c.push(["Kopplung",s.pairing?"aktiv":s.bonds+" Bond(s)",s.pairing?"warn":""]);c.push(["LED-Report",s.raw||"-",""])}
$("stat").innerHTML=c.map(x=>`<div>${x[0]}<b class="${x[2]}">${x[1]}</b></div>`).join("");
if(s.leds){for(let i=0;i<12;i++){const d=$("d"+i);if(d)d.className="dot"+(s.leds[i]==2?" on":s.leds[i]==3?" blink":"")}}
$("fbcard").hidden=!s.fb;$("fbexp").hidden=!s.fb;
if(s.fb){const f=s.fb;$("fbstat").innerHTML=[["Link",f.on?f.state:"aus",f.conn?"ok":f.on?"":"warn"],
["Adresse",f.addr||"-",""],["RSSI",f.conn?f.rssi+" dBm":"-",""],["Akku",f.battery>=0?f.battery+" %":"-",""]]
.map(x=>`<div>${x[0]}<b class="${x[2]}">${x[1]}</b></div>`).join("");
$("fbon").textContent=f.on?"FB-Link aus":"FB-Link an";
const a=document.activeElement;if(a!==$("fbwin")&&a!==$("fbitvl")&&a!==$("fbmode")){$("fbwin").value=f.win;$("fbitvl").value=f.itvl;$("fbmode").value=f.mode}
const w=f.wake_log||[];$("wakes").textContent=w.length?"Uptime   Adv-Typ    RSSI Anz Adv>Con Con>Enc Enc>Key Key Ber Verb.s Grund\n"+w.map(r=>[(Math.floor(r[0]/60)+":"+String(r[0]%60).padStart(2,"0")).padStart(8),r[1].padEnd(10),String(r[2]).padStart(4),String(r[3]).padStart(4),String(r[4]).padStart(7),String(r[5]).padStart(7),String(r[6]).padStart(7),r[7].padStart(3),String(r[8]).padStart(3),String(r[9]).padStart(6),r[10]].join(" ")).join("\n"):""}
document.querySelectorAll(".key").forEach(b=>b.disabled=!s.ble&&!s.is_bfb5)}
async function poll(){try{S=await(await fetch("/api/state")).json();render();
const l=await(await fetch("/api/log?since="+seq)).json();if(l.lines.length){const el=$("log"),end=el.scrollTop+el.clientHeight>=el.scrollHeight-20;
el.textContent+=l.lines.join("\n")+"\n";if(el.textContent.length>40000)el.textContent=el.textContent.slice(-30000);if(end)el.scrollTop=el.scrollHeight}seq=l.seq}
catch(e){$("stat").innerHTML='<div>Verbindung<b class="bad">ESP32 nicht erreichbar</b></div>'}}
poll();setInterval(poll,3000);
</script></body></html>)HTML";
