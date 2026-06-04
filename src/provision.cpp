#include "provision.h"
#include "crypto.h"
#include "ui.h"
#include "config.h"
#include "api.h"
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <time.h>

static WebServer  webServer(80);
static DNSServer  dnsServer;
static Preferences prefs;
static const byte DNS_PORT = 53;

// ── Token test ───────────────────────────────────────────
// The browser can't reach the Anthropic API itself (it's on the device's AP,
// with no internet, and the API blocks browser CORS). So /test hands the
// credentials to the device, which connects to the real WiFi (AP_STA) and
// probes the API. Connecting STA can briefly move the AP to the router's
// channel and drop the browser, so the test runs asynchronously and the
// browser polls /teststatus until a result is ready.
enum TestState { TEST_IDLE, TEST_PENDING, TEST_RUNNING, TEST_OK, TEST_FAIL };
static volatile TestState testState = TEST_IDLE;
static char   testMsg[80] = "";
static String testSsid, testPass, testToken;
// AP name/pass kept so the test can redraw the setup screen when it finishes.
static char   apNameSaved[24] = "";
static char   apPassSaved[16] = "";

static const char SETUP_HTML[] PROGMEM = R"rawhtml(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>Claude Monitor Setup</title>
<style>
  :root{--bg:#191919;--card:#252525;--border:#3a3a3a;--text:#e0e0e0;
        --dim:#888;--accent:#e8733a;--cyan:#f0a050;--red:#f66}
  *{box-sizing:border-box;margin:0;font-family:system-ui,-apple-system,sans-serif}
  body{background:var(--bg);color:var(--text);padding:8px;min-height:100vh}
  .card{background:var(--card);border:1px solid var(--border);border-radius:12px;
        padding:14px 18px;max-width:420px;margin:0 auto}
  h1{color:var(--accent);font-size:1.4em;margin-bottom:2px}
  .sub{color:var(--dim);font-size:.85em;margin-bottom:12px}
  .field{margin-bottom:10px}
  label{display:block;font-size:.85em;color:var(--dim);margin-bottom:4px}
  input,select{width:100%;padding:8px 10px;border:1px solid var(--border);
               border-radius:8px;background:var(--bg);color:var(--text);font-size:1em;outline:0}
  input:focus{border-color:var(--cyan)}
  input[type=password]{font-family:monospace;letter-spacing:1px}
  .pin-input{width:160px;text-align:center;letter-spacing:10px;font-size:1.5em}
  .row{display:flex;gap:12px}
  .row .field{flex:1}
  .hint{font-size:.75em;color:var(--dim);margin-top:4px}
  .warn{font-size:.8em;color:var(--red);margin-top:2px}
  button{margin-top:12px;width:100%;padding:10px;border:none;border-radius:8px;
         background:var(--accent);color:var(--bg);font-weight:700;font-size:1em;cursor:pointer}
  button:active{opacity:.8}
  button:disabled{opacity:.5;cursor:wait}
  .test-btn{background:transparent;border:1px solid var(--accent);color:var(--accent)}
  #status{margin-top:8px;font-size:.9em;text-align:center;min-height:1.2em}
  .ok{color:#4f4} .err{color:var(--red)}
  .divider{border-top:1px solid var(--border);margin:12px 0 10px}
  .section-label{font-size:.75em;color:var(--dim);text-transform:uppercase;
                 letter-spacing:1px;margin-bottom:10px}
</style>
</head>
<body>
<div class="card">
  <h1>Claude Usage Monitor</h1>
  <p class="sub">One-time setup. Token is AES-256 encrypted on device only.</p>

  <form id="f">
    <div class="section-label">WiFi Network (2.4 GHz only)</div>
    <div class="field">
      <label for="ssid">SSID</label>
      <input id="ssid" name="ssid" required maxlength="32" autocomplete="off"
             placeholder="Your WiFi network name">
    </div>
    <div class="field">
      <label for="wifipass">Password</label>
      <input id="wifipass" name="wifipass" type="password" maxlength="64"
             autocomplete="off" placeholder="Leave empty for open network">
    </div>

    <div class="divider"></div>
    <div class="section-label">Claude Credentials</div>

    <div class="field">
      <label for="token">OAuth Token</label>
      <input id="token" name="token" type="password" required maxlength="256"
             autocomplete="off" placeholder="sk-ant-oat01-...">
      <div class="hint">Run <code>claude setup-token</code> in terminal to generate (valid 1 year)</div>
    </div>
    <div class="field">
      <label for="pin">Encryption PIN</label>
      <input id="pin" name="pin" type="password" required class="pin-input"
             pattern="\d{4}" minlength="4" maxlength="4" inputmode="numeric"
             autocomplete="off" placeholder="····">
      <div class="hint">Exactly 4 digits. You'll enter this on the device at each boot.</div>
      <div class="warn">PIN is never stored anywhere. Forget it = factory reset.</div>
    </div>

    <div class="divider"></div>
    <div class="section-label">Preferences</div>

    <div class="row">
      <div class="field">
        <label for="poll_sec">Refresh interval</label>
        <select id="poll_sec" name="poll_sec">
          <option value="30">30 sec</option>
          <option value="60" selected>60 sec</option>
          <option value="120">2 min</option>
          <option value="300">5 min</option>
        </select>
      </div>
      <div class="field">
        <label for="brightness">Screen brightness</label>
        <select id="brightness" name="brightness">
          <option value="1">Dim</option>
          <option value="2" selected>Normal</option>
          <option value="3">Bright</option>
        </select>
      </div>
    </div>

    <div class="field">
      <label for="device_name">Device name (header label)</label>
      <input id="device_name" name="device_name" maxlength="32"
             placeholder="Claude Monitor" autocomplete="off">
    </div>

    <button type="button" id="testbtn" class="test-btn">Test token</button>
    <button type="submit" id="btn">Save & Reboot Device</button>
    <div id="status"></div>
  </form>
</div>

<script>
document.getElementById('testbtn').addEventListener('click',async()=>{
  const tb=document.getElementById('testbtn'),st=document.getElementById('status'),f=document.getElementById('f');
  if(!f.ssid.value||!f.token.value){st.className='err';st.textContent='Enter SSID and token first.';return;}
  tb.disabled=true;st.className='';st.textContent='Testing... result also shows on the device screen.';
  try{
    await fetch('/test',{method:'POST',
      headers:{'Content-Type':'application/x-www-form-urlencoded'},
      body:new URLSearchParams({ssid:f.ssid.value,wifipass:f.wifipass.value,token:f.token.value})});
  }catch(x){}
  let tries=0;
  const poll=async()=>{
    tries++;
    try{
      const r=await fetch('/teststatus',{cache:'no-store'});
      const j=await r.json();
      if(j.state==='ok'){st.className='ok';st.textContent='✓ '+j.msg;tb.disabled=false;return;}
      if(j.state==='fail'){st.className='err';st.textContent='✗ '+j.msg;tb.disabled=false;return;}
    }catch(e){}
    if(tries>40){st.className='err';st.textContent='See the result on the device screen. Reconnect to the setup WiFi to continue.';tb.disabled=false;return;}
    setTimeout(poll,1500);
  };
  setTimeout(poll,2000);
});
document.getElementById('f').addEventListener('submit',async(e)=>{
  e.preventDefault();
  const btn=document.getElementById('btn'),st=document.getElementById('status');
  btn.disabled=true;st.className='';st.textContent='Encrypting and saving...';
  try{
    const r=await fetch('/provision',{method:'POST',
      headers:{'Content-Type':'application/x-www-form-urlencoded'},
      body:new URLSearchParams(new FormData(e.target))});
    if(r.ok){st.className='ok';st.textContent='Saved! Device rebooting now...';}
    else{st.className='err';st.textContent='Error: '+await r.text();btn.disabled=false;}
  }catch(x){st.className='ok';st.textContent='Device rebooting (connection closed).';}
});
</script>
</body>
</html>)rawhtml";

static void handleRoot() {
    webServer.send(200, "text/html", FPSTR(SETUP_HTML));
}

static void handleProvision() {
    String ssid       = webServer.arg("ssid");
    String wifipass   = webServer.arg("wifipass");
    String token      = webServer.arg("token");
    String pin        = webServer.arg("pin");
    String pollStr    = webServer.arg("poll_sec");
    String brightStr  = webServer.arg("brightness");
    String nameStr    = webServer.arg("device_name");

    if (ssid.isEmpty() || token.isEmpty() || pin.length() != 4) {
        webServer.send(400, "text/plain", "SSID, token and a 4-digit PIN are required.");
        return;
    }

    EncryptedBlob blob;
    if (!encryptToken(token.c_str(), pin.c_str(), blob)) {
        webServer.send(500, "text/plain", "Encryption failed.");
        return;
    }

    int pollSec = pollStr.isEmpty() ? DEFAULT_POLL_SEC : constrain(pollStr.toInt(), MIN_POLL_SEC, MAX_POLL_SEC);
    int bright  = brightStr.isEmpty() ? DEFAULT_BRIGHTNESS : constrain(brightStr.toInt(), 0, 3);
    if (nameStr.isEmpty()) nameStr = "Claude Monitor";

    prefs.begin(NVS_NAMESPACE, false);
    prefs.putString("ssid", ssid);
    prefs.putString("wifipass", wifipass);
    prefs.putBytes("blob", &blob, sizeof(blob));
    prefs.putInt("poll_sec", pollSec);
    prefs.putInt("brightness", bright);
    prefs.putString("dev_name", nameStr);
    prefs.putBool("provisioned", true);
    prefs.end();

    webServer.send(200, "text/plain", "OK");
    delay(1500);
    ESP.restart();
}

static void handleNotFound() {
    webServer.sendHeader("Location", "http://192.168.4.1/", true);
    webServer.send(302, "text/plain", "");
}

// POST /test — stash credentials and request a probe; the actual connect runs
// in the portal loop so this responds before any channel hop drops the client.
static void handleTest() {
    testSsid  = webServer.arg("ssid");
    testPass  = webServer.arg("wifipass");
    testToken = webServer.arg("token");

    if (testSsid.isEmpty() || testToken.isEmpty()) {
        webServer.send(400, "text/plain", "SSID and token are required to test.");
        return;
    }

    strlcpy(testMsg, "Connecting and probing API...", sizeof(testMsg));
    testState = TEST_PENDING;
    webServer.send(200, "text/plain", "testing");
}

// GET /teststatus — current probe result as JSON for the browser to poll.
static void handleTestStatus() {
    const char* s;
    switch (testState) {
        case TEST_PENDING:
        case TEST_RUNNING: s = "testing"; break;
        case TEST_OK:      s = "ok";      break;
        case TEST_FAIL:    s = "fail";    break;
        default:           s = "idle";    break;
    }
    String json = String("{\"state\":\"") + s + "\",\"msg\":\"" + testMsg + "\"}";
    webServer.send(200, "application/json", json);
}

// Blocking probe: join the real WiFi, sync time (TLS needs a valid clock),
// then reuse fetchUsage() as the token check. Runs from the portal loop.
static void runTokenTest() {
    // The single radio means joining the WiFi can drop the setup AP and the
    // browser with it, so the result is also shown on the device screen — it's
    // the reliable channel even when the web page never gets the poll response.
    uiBootProgress(40, "Testing token...");

    WiFi.mode(WIFI_AP_STA);                 // keep the setup AP up while we join
    WiFi.begin(testSsid.c_str(), testPass.c_str());

    int ticks = 0;
    while (WiFi.status() != WL_CONNECTED) {
        delay(250);
        if (++ticks > WIFI_CONNECT_TIMEOUT_S * 4) {
            strlcpy(testMsg, "WiFi connect failed (check SSID/password)", sizeof(testMsg));
            testState = TEST_FAIL;
            uiError("TOKEN TEST", "WiFi connect failed");
            delay(3000);
            uiSetupScreen(apNameSaved, apPassSaved);
            return;
        }
    }

    uiBootProgress(70, "Probing API...");

    // api.anthropic.com cert validation fails without a real clock.
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    struct tm t;
    getLocalTime(&t, 5000);

    UsageData u;
    if (fetchUsage(testToken.c_str(), u)) {
        snprintf(testMsg, sizeof(testMsg), "Token OK - 5H %.0f%% / 7D %.0f%%", u.h5, u.d7);
        testState = TEST_OK;
        char scr[24];
        snprintf(scr, sizeof(scr), "OK 5H%.0f%% 7D%.0f%%", u.h5, u.d7);
        uiBootProgress(100, scr);
    } else if (strcmp(u.error, "auth_failed") == 0) {
        strlcpy(testMsg, "Invalid token (401 from API)", sizeof(testMsg));
        testState = TEST_FAIL;
        uiError("TOKEN INVALID", "401 from API");
    } else {
        snprintf(testMsg, sizeof(testMsg), "API error: %s", u.error);
        testState = TEST_FAIL;
        uiError("TOKEN TEST", u.error);
    }

    delay(3000);
    uiSetupScreen(apNameSaved, apPassSaved);
}

void runProvisioningPortal(const char* apName, const char* apPass) {
    strlcpy(apNameSaved, apName, sizeof(apNameSaved));
    strlcpy(apPassSaved, apPass, sizeof(apPassSaved));

    WiFi.mode(WIFI_AP);
    WiFi.softAP(apName, apPass);
    delay(100);

    dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

    webServer.on("/", HTTP_GET, handleRoot);
    webServer.on("/provision", HTTP_POST, handleProvision);
    webServer.on("/test", HTTP_POST, handleTest);
    webServer.on("/teststatus", HTTP_GET, handleTestStatus);
    webServer.onNotFound(handleNotFound);
    webServer.begin();

    uiSetupScreen(apName, apPass);

    while (true) {
        dnsServer.processNextRequest();
        webServer.handleClient();
        if (testState == TEST_PENDING) {
            testState = TEST_RUNNING;       // blocks the loop until the probe ends
            runTokenTest();
        }
        delay(2);
    }
}
