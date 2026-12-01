// 主题固定为浅色(深色模式已移除)
    var WEB_ASSET_HASH = '{{ASSET_HASH}}';
    var webConfig = null, webConfigReq = null;
    var loadedPanels = {};
    var panelSeq = 0, currentPanel = '', panelFetchCtrl = null;
    var messageSeq = 0, messageAbort = null;

    function ensureConfig(force) {
      if (force) { webConfig = null; webConfigReq = null; }
      if (webConfig) return Promise.resolve(webConfig);
      if (!webConfigReq) {
        webConfigReq = fetch('/config.json?_=' + Date.now(), { cache: 'no-store' }).then(function(r){
          if (!r.ok) throw new Error('config ' + r.status);
          return r.json();
        }).then(function(d) {
          webConfig = d || {};
          if (typeof webConfig.tzOffsetMin === 'number') devTz = webConfig.tzOffsetMin;
          return webConfig;
        }).catch(function(e) {
          webConfigReq = null;  // 临时网络/认证失败不能污染后续面板加载
          throw e;
        });
      }
      return webConfigReq;
    }
    function jsonOrThrow(r) {
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.json();
    }
    function csrfFetch(url, opt) {
      opt = opt || {};
      var headers = {};
      if (opt.headers) {
        Object.keys(opt.headers).forEach(function(k){ headers[k] = opt.headers[k]; });
      }
      headers['X-SMS-CSRF'] = '1';
      opt.headers = headers;
      return fetch(url, opt);
    }
    function textOrThrow(r) {
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.text();
    }
    function checked(v) { return v ? 'checked' : ''; }
    function buildTzOptions(sel) {
      var zones = [
        [480,'UTC+8 北京/香港'], [540,'UTC+9 东京'], [420,'UTC+7 曼谷'], [330,'UTC+5:30 印度'],
        [60,'UTC+1 中欧'], [0,'UTC/GMT'], [-300,'UTC-5 纽约'], [-360,'UTC-6 芝加哥'], [-480,'UTC-8 洛杉矶']
      ];
      var html = zones.map(function(z){ return '<option value="' + z[0] + '"' + (z[0] == sel ? ' selected' : '') + '>' + z[1] + '</option>'; }).join('');
      // 导入的配置可能带非预置时区值：不追加选中项的话浏览器会回落到第一项，
      // 下次"保存时间"就把时区悄悄改写成 UTC+8
      var known = zones.some(function(z){ return z[0] == sel; });
      if (!known && sel !== undefined && sel !== null && sel !== '') {
        html += '<option value="' + parseInt(sel, 10) + '" selected>UTC 偏移 ' + parseInt(sel, 10) + ' 分钟</option>';
      }
      return html;
    }
    function buildWifiTxPowerOptions(current) {
      var levels = [[8,'2'],[20,'5'],[28,'7'],[34,'8.5（SuperMini 推荐）'],[44,'11'],[52,'13'],[56,'14'],[60,'15'],[66,'16.5'],[72,'18'],[80,'20']];
      current = Number(current) || 34;
      return levels.map(function(x){ return '<option value="' + x[0] + '"' + (x[0] === current ? ' selected' : '') + '>' + x[1] + ' dBm</option>'; }).join('');
    }
    function pushTypeOptions(type) {
      var opts = [
        [1,'POST JSON（通用格式）'], [2,'Bark（iOS推送）'], [3,'GET请求（参数在URL中）'], [4,'钉钉机器人'],
        [5,'PushPlus'], [6,'Server酱'], [7,'自定义模板'], [8,'飞书机器人'], [9,'Gotify'], [10,'Telegram Bot']
      ];
      return opts.map(function(o){ return '<option value="' + o[0] + '"' + (o[0] == type ? ' selected' : '') + '>' + o[1] + '</option>'; }).join('');
    }
    function pushKeyInputType(type, slot) {
      type = parseInt(type) || 1;
      if (slot === 1 && (type === 2 || type === 4 || type === 5 || type === 6 || type === 8 || type === 9)) return 'password';
      if (slot === 2 && type === 10) return 'password';
      return 'text';
    }
    function setPushKeyInputTypes(idx, type) {
      var key1 = document.getElementById('key1' + idx), key2 = document.getElementById('key2' + idx);
      try { if (key1) key1.type = pushKeyInputType(type, 1); } catch (e) {}
      try { if (key2) key2.type = pushKeyInputType(type, 2); } catch (e) {}
    }
    function syncPushKeyKeepState(idx, type) {
      for (var slot = 1; slot <= 2; slot++) {
        var keep = document.getElementById('key' + slot + 'Keep' + idx);
        if (!keep || keep.dataset.saved !== '1') continue;
        var match = String(type) === keep.dataset.redactedType;
        keep.value = match ? '1' : '0';
        var clear = document.getElementById('key' + slot + 'ClearWrap' + idx);
        var hint = document.getElementById('key' + slot + 'SavedHint' + idx);
        if (clear) clear.style.display = match ? '' : 'none';
        if (hint) hint.style.display = match ? '' : 'none';
        if (!match) {
          var cb = document.querySelector('[name="push' + idx + 'key' + slot + 'Clear"]');
          if (cb) cb.checked = false;
        }
      }
    }
    function pushKeyControl(idx, slot, type, value, ch) {
      var key = 'key' + slot;
      var redacted = !!ch[key + 'Redacted'], set = !!ch[key + 'Set'];
      var name = 'push' + idx + key;
      var html = '<input type="' + pushKeyInputType(type, slot) + '" name="' + name + '" id="' + key + idx + '" value="' + htmlEsc(value || '') + '">';
      html += '<input type="hidden" name="' + name + 'Keep" id="' + key + 'Keep' + idx + '" value="' + (redacted && set ? '1' : '0') + '" data-saved="' + (redacted && set ? '1' : '0') + '" data-redacted-type="' + type + '">';
      if (redacted && set) {
        html += '<label class="schedule-switch" id="' + key + 'ClearWrap' + idx + '" style="margin-top:6px;"><input type="checkbox" name="' + name + 'Clear"> 清除已保存参数</label>';
        html += '<p class="form-hint" id="' + key + 'SavedHint' + idx + '">已保存，留空不修改；填写新值会覆盖。</p>';
      }
      return html;
    }
    function buildSimCredentials(items) {
      items = items || [];
      var html = '';
      for (var i = 0; i < 5; i++) {
        var item = items[i] || {}, idx = String(i);
        html += '<details class="config-item sim-credential" id="simCredential' + idx + '"' + (item.iccid ? '' : ' hidden') + '>';
        html += '<summary><span class="config-item-index">SIM ' + (i + 1) + '</span><span class="config-item-name" id="simCredentialName' + idx + '">' + htmlEsc(configItemName('sim', item.iccid)) + '</span></summary><div class="config-item-body">';
        html += '<div class="form-group"><label class="form-label" for="simIccid' + idx + '">ICCID</label><input class="form-input" name="sim' + idx + 'Iccid" inputmode="text" id="simIccid' + idx + '" autocapitalize="characters" spellcheck="false" maxlength="22" value="' + htmlEsc(item.iccid || '') + '" oninput="updateConfigItemName(\'sim\',' + i + ',this.value)" placeholder="输入完整 ICCID"></div>';
        html += '<div class="sim-credential-grid">';
        html += '<div class="form-group"><label>PIN</label><input class="form-input" type="password" name="sim' + idx + 'Pin" inputmode="numeric" minlength="4" maxlength="8" autocomplete="new-password" placeholder="' + (item.pinSet ? '已保存，留空不修改' : '4–8 位数字') + '"></div>';
        html += '<div class="form-group"><label>PIN 最大失败次数</label><input class="form-input" type="number" name="sim' + idx + 'PinMax" min="1" max="2" value="' + (item.pinMax || 1) + '"></div>';
        html += '<div class="form-group"><label>PUK</label><input class="form-input" type="password" name="sim' + idx + 'Puk" inputmode="numeric" minlength="8" maxlength="8" autocomplete="new-password" placeholder="' + (item.pukSet ? '已保存，留空不修改' : '8 位数字') + '"></div>';
        html += '<div class="form-group"><label>PUK 最大失败次数</label><input class="form-input" type="number" name="sim' + idx + 'PukMax" min="1" max="5" value="' + (item.pukMax || 1) + '"></div>';
        html += '</div><p class="form-hint">失败计数：PIN ' + (item.pinFailed || 0) + '/' + (item.pinMax || 1) + '，PUK ' + (item.pukFailed || 0) + '/' + (item.pukMax || 1) + '。修改对应凭据会清零该计数。</p>';
        html += '<div class="btn-row"><label class="schedule-switch"><input type="checkbox" name="sim' + idx + 'ResetPin"> 保存时重置 PIN 计数</label><label class="schedule-switch"><input type="checkbox" name="sim' + idx + 'ResetPuk"> 保存时重置 PUK 计数</label></div>';
        html += '<div class="config-item-actions"><button type="button" class="btn btn-danger btn-sm" onclick="removeSimCredential(' + i + ')">删除凭据</button></div></div></details>';
      }
      var count = items.filter(function(item) { return !!item.iccid; }).length;
      html += configListControls('sim', count);
      return html;
    }
    // 保留全部槽位字段参与提交：隐藏空槽位不会改变后端保存与删除契约。
    function configItemName(kind, value) {
      if (!value) return kind === 'sim' ? '待填写 ICCID' : '待填写网络名称';
      return kind === 'sim' && value.length > 8 ? value.slice(0, 4) + ' ···· ' + value.slice(-4) : value;
    }
    function configListControls(kind, count) {
      var label = kind === 'sim' ? 'SIM 凭据' : 'WiFi 网络';
      return '<p class="config-empty" id="' + kind + 'ConfigEmpty"' + (count ? ' hidden' : '') + '>尚未添加' + label + '，需要时点击下方添加。</p>' +
        '<button type="button" class="btn btn-secondary btn-add" id="' + kind + 'ConfigAdd" onclick="addConfigItem(\'' + kind + '\')"' + (count >= 5 ? ' disabled' : '') + '>+ 添加 ' + label + ' <span id="' + kind + 'ConfigCount">' + count + ' / 5</span></button>';
    }
    function updateConfigItemName(kind, index, value) {
      var el = document.getElementById((kind === 'sim' ? 'simCredentialName' : 'wifiNetworkName') + index);
      if (el) el.textContent = configItemName(kind, value);
    }
    function refreshConfigList(kind) {
      var prefix = kind === 'sim' ? 'simCredential' : 'wifiNetwork', count = 0;
      for (var i = 0; i < 5; i++) {
        var item = document.getElementById(prefix + i);
        if (item && !item.hidden) count++;
      }
      var btn = document.getElementById(kind + 'ConfigAdd'), empty = document.getElementById(kind + 'ConfigEmpty'), counter = document.getElementById(kind + 'ConfigCount');
      if (btn) btn.disabled = count >= 5;
      if (empty) empty.hidden = count > 0;
      if (counter) counter.textContent = count + ' / 5';
    }
    function addConfigItem(kind) {
      var prefix = kind === 'sim' ? 'simCredential' : 'wifiNetwork';
      for (var i = 0; i < 5; i++) {
        var item = document.getElementById(prefix + i);
        if (!item || !item.hidden) continue;
        item.hidden = false;
        item.open = true;
        refreshConfigList(kind);
        var input = item.querySelector('input');
        if (input) input.focus();
        return;
      }
    }
    function removeSimCredential(index) {
      var item = document.getElementById('simCredential' + index);
      if (!item) return;
      item.querySelectorAll('input').forEach(function(input) {
        if (input.type === 'checkbox') input.checked = false;
        else if (input.type === 'number') input.value = '1';
        else input.value = '';
        if (input.type === 'password') input.placeholder = input.name.indexOf('Puk') >= 0 ? '8 位数字' : '4–8 位数字';
      });
      item.hidden = true;
      item.open = false;
      updateConfigItemName('sim', index, '');
      refreshConfigList('sim');
      var btn = document.getElementById('simConfigAdd');
      if (btn) btn.focus();
      showToast('凭据已移除，保存蜂窝设置后生效', 'info');
    }
    function buildPushChannels(chans) {
      chans = chans || [];
      var html = '';
      for (var i = 0; i < 5; i++) {
        var ch = chans[i] || {}, idx = String(i), en = !!ch.enabled;
        var pushType = ch.type || 1;
        var defName = '通道' + (i + 1);
        var configured = en || !!ch.url || !!ch.key1 || !!ch.key1Set || !!ch.key2 || !!ch.key2Set ||
          !!ch.customBody || (pushType && pushType != 1) || (ch.name && ch.name !== defName);
        var folded = !en;
        html += '<div class="push-channel' + (en ? ' enabled' : '') + (folded ? ' folded' : '') + (configured ? ' configured' : '') + '" id="channel' + idx + '" data-configured="' + (configured ? '1' : '0') + '">';
        html += '<div class="push-channel-header">';
        html += '<label class="switch-inline"><input type="checkbox" class="switch-input" name="push' + idx + 'en" id="push' + idx + 'en" onchange="toggleChannel(' + idx + ')"' + (en ? ' checked' : '') + '><span class="switch-slider"></span></label>';
        html += '<label for="push' + idx + 'en" class="label-inline">启用推送通道 ' + (i + 1) + '</label>';
        html += '<span class="ch-summary" id="chsum' + idx + '"></span>';
        html += '<button type="button" class="btn btn-danger btn-sm" onclick="deleteChannel(' + idx + ')">删除</button>';
        html += '<button type="button" class="channel-fold" onclick="toggleChannelBody(' + idx + ')" id="foldBtn' + idx + '">展开</button>';
        html += '</div><div class="push-channel-body">';
        html += '<div class="form-group"><label>通道名称</label><input type="text" name="push' + idx + 'name" value="' + htmlEsc(ch.name || defName) + '" placeholder="自定义名称" oninput="updateChannelSummary(' + idx + ')"></div>';
        html += '<div class="form-group"><label>推送方式</label><select name="push' + idx + 'type" id="push' + idx + 'type" onchange="updateTypeHint(' + idx + ')">' + pushTypeOptions(pushType) + '</select><div class="push-type-hint" id="hint' + idx + '"></div></div>';
        html += '<div class="form-group"><label id="urllabel' + idx + '">推送URL/Webhook</label><input type="text" name="push' + idx + 'url" id="url' + idx + '" value="' + htmlEsc(ch.url || '') + '" placeholder="http://your-server.com/api 或 webhook地址"></div>';
        html += '<div id="extra' + idx + '" style="display:none;"><div class="form-group"><label id="key1label' + idx + '">参数1</label>' + pushKeyControl(idx, 1, pushType, ch.key1, ch) + '</div>';
        html += '<div class="form-group" id="key2group' + idx + '"><label id="key2label' + idx + '">参数2</label>' + pushKeyControl(idx, 2, pushType, ch.key2, ch) + '</div>';
        html += '<details class="bark-advanced" id="barkAdvanced' + idx + '" style="display:none;"><summary>Bark 高级参数 <span class="bark-summary" id="barkSummary' + idx + '"></span></summary><div class="bark-params" id="barkParams' + idx + '"><div class="bark-param-grid">';
        html += '<div class="form-group"><label>副标题 subtitle</label><input type="text" id="bark_subtitle' + idx + '" data-bark-key="subtitle" placeholder="可选"></div>';
        html += '<div class="form-group"><label>分组 group</label><input type="text" id="bark_group' + idx + '" data-bark-key="group" placeholder="SMS"></div>';
        html += '<div class="form-group"><label>中断级别 level</label><select id="bark_level' + idx + '" data-bark-key="level"><option value="">默认 active</option><option value="active">active</option><option value="timeSensitive">timeSensitive</option><option value="passive">passive</option><option value="critical">critical</option></select></div>';
        html += '<div class="form-group"><label>铃声 sound</label><input type="text" id="bark_sound' + idx + '" data-bark-key="sound" placeholder="bell / minuet"></div>';
        html += '<div class="form-group"><label>角标 badge</label><input type="number" id="bark_badge' + idx + '" data-bark-key="badge" placeholder="1"></div>';
        html += '<div class="form-group"><label>保存秒数 ttl</label><input type="number" id="bark_ttl' + idx + '" data-bark-key="ttl" placeholder="3600"></div>';
        html += '<div class="form-group"><label>图标 icon</label><input type="url" id="bark_icon' + idx + '" data-bark-key="icon" placeholder="https://.../icon.png"></div>';
        html += '<div class="form-group"><label>图片 image</label><input type="url" id="bark_image' + idx + '" data-bark-key="image" placeholder="https://.../image.jpg"></div>';
        html += '<div class="form-group"><label>点击 URL</label><input type="text" id="bark_url' + idx + '" data-bark-key="url" placeholder="https://... 或 URL Scheme"></div>';
        html += '<div class="form-group"><label>复制内容 copy</label><input type="text" id="bark_copy' + idx + '" data-bark-key="copy" placeholder="{message}"></div>';
        html += '<div class="form-group"><label>自动复制 autoCopy</label><select id="bark_autoCopy' + idx + '" data-bark-key="autoCopy"><option value="">跟随 App</option><option value="1">开启</option><option value="0">关闭</option></select></div>';
        html += '<div class="form-group"><label>保存历史 isArchive</label><select id="bark_isArchive' + idx + '" data-bark-key="isArchive"><option value="">跟随 App</option><option value="1">保存</option><option value="0">不保存</option></select></div>';
        html += '<div class="form-group"><label>持续响铃 call</label><select id="bark_call' + idx + '" data-bark-key="call"><option value="">关闭</option><option value="1">开启</option></select></div>';
        html += '<div class="form-group"><label>点击动作 action</label><select id="bark_action' + idx + '" data-bark-key="action"><option value="">默认</option><option value="alert">alert 弹窗</option></select></div>';
        html += '<div class="form-group"><label>通知 ID id</label><input type="text" id="bark_id' + idx + '" data-bark-key="id" placeholder="同 ID 会更新通知"></div>';
        html += '<div class="form-group"><label>其它参数</label><input type="text" id="bark_other' + idx + '" placeholder="markdown=...&ciphertext=..."></div>';
        html += '</div><p class="form-hint">保存时会自动合成为 Bark 参数；可用 {sender} {receiver} {message} {timestamp} 占位符。</p></div></details></div>';
        html += '<div id="custom' + idx + '" style="display:none;"><div class="form-group"><label>请求体模板（使用 {sender} {receiver} {local_number} {message} {timestamp} 占位符）</label><textarea name="push' + idx + 'body" rows="4" style="width:100%;font-family:monospace;">' + htmlEsc(ch.customBody || '') + '</textarea></div></div>';
        html += '<button type="button" class="btn btn-secondary btn-sm" onclick="testPush(' + idx + ', this)">测试推送</button><div class="result-box" id="pushTestResult' + idx + '"></div>';
        html += '</div></div>';
      }
      return html;
    }
    function renderConfigTemplate(html) {
      if (!/%([A-Z0-9_]{2,})%/.test(html)) return html;
      var c = webConfig || {};
      var map = {
        WEB_USER: htmlEsc(c.webUser || ''), WEB_PASS: htmlEsc(c.webPass || ''),
        SMTP_SERVER: htmlEsc(c.smtpServer || ''), SMTP_PORT: String(c.smtpPort || 465),
        SMTP_USER: htmlEsc(c.smtpUser || ''), SMTP_PASS: htmlEsc(c.smtpPass || ''), SMTP_SEND_TO: htmlEsc(c.smtpSendTo || ''),
        ADMIN_PHONE: htmlEsc(c.adminPhone || ''), NUMBER_BLACK_LIST: htmlEsc(c.numberBlackList || ''), FORWARD_RULES: htmlEsc(c.forwardRules || ''),
        EMAIL_EN: checked(c.emailEnabled), PUSH_EN: checked(c.pushEnabled),
        NTP: htmlEsc(c.ntpServer || ''), MDNS_HOST: htmlEsc(c.mdnsHost || 'sms'), RB_CHECKED: checked(c.rebootEnabled), RB_HOUR: String(c.rebootHour == null ? 4 : c.rebootHour),
        HB_CHECKED: checked(c.hbEnabled), HB_HOUR: String(c.hbHour == null ? 9 : c.hbHour), TZ_OPTIONS: function(){ return buildTzOptions(c.tzOffsetMin); },
        SMS_HEALTH_CHECKED: checked(c.smsHealthEnabled), SMS_HEALTH_HOUR: String(c.smsHealthHour == null ? 10 : c.smsHealthHour), SMS_HEALTH_NOTIFY_CHECKED: checked(c.smsHealthNotify !== false),
        DATA_CHECKED: checked(c.dataEnabled), ROAMING_CHECKED: checked(c.roamingEnabled !== false),
        APN: htmlEsc(c.apn || ''), PHONE_NUMBER: htmlEsc(c.phoneNumber || ''),
        OPERATOR_PLMN: htmlEsc(c.operatorPlmn || ''), PUSH_CHANNELS: function(){ return buildPushChannels(c.pushChannels); },
        WIFI_NETWORKS: function(){ return buildWifiNetworks(c.wifiNetworks); }, WIFI_TX_POWER_OPTIONS: function(){ return buildWifiTxPowerOptions(c.wifiTxPowerQuarterDbm); }, SIM_CREDENTIALS: function(){ return buildSimCredentials(c.simCredentials); },
        NETLED_CHECKED: checked(c.netLedEnabled !== false), CALLNOTIFY_CHECKED: checked(c.callNotifyEnabled !== false)
      };
      // 只生成当前模板需要的表单，同一占位符重复出现时复用结果。
      return html.replace(/%([A-Z0-9_]{2,})%/g, function(m, k){
        if (!Object.prototype.hasOwnProperty.call(map, k)) return m;
        if (typeof map[k] === 'function') map[k] = map[k]();
        return map[k];
      });
    }
    function clearPanelTimers() {
      if (pingPollTimer) { clearTimeout(pingPollTimer); pingPollTimer = null; }
      if (kaRunTimer) { clearTimeout(kaRunTimer); kaRunTimer = null; }
      if (stTimer) { clearTimeout(stTimer); stTimer = null; }
      if (esimTimer) { clearTimeout(esimTimer); esimTimer = null; }
      if (latestOtpTimer) { clearTimeout(latestOtpTimer); latestOtpTimer = null; }
    }
    function cleanupPanelRuntime() {
      messageSeq++;
      if (messageAbort) { messageAbort.abort(); messageAbort = null; }
      stopLogPoll();
      stopStatusPoll();
      if (statusAbort) { try { statusAbort.abort(); } catch (e) {} statusAbort = null; }
      clearPanelTimers();
      stBuilt = false;
      stDirty = false;
      if (pushTestTimers) {
        for (var k in pushTestTimers) {
          if (Object.prototype.hasOwnProperty.call(pushTestTimers, k) && pushTestTimers[k]) {
            clearTimeout(pushTestTimers[k]);
            pushTestTimers[k] = null;
          }
        }
      }
      pushTestBtns = {};
      closeMsgDrawer();
      closeSmsModal();
    }
    function syncSmsTabs() {
      var recv = document.getElementById('tabRecv');
      var sent = document.getElementById('tabSent');
      if (recv) recv.classList.toggle('active', smsBox === 'recv');
      if (sent) sent.classList.toggle('active', smsBox === 'sent');
    }
    function panelHook(name) {
      if (name === 'log') { initLogPanel(); } else { stopLogPoll(); }
      if (name === 'overview') { loadStatus(); loadLatestOtp(); startStatusPoll(); } else { stopStatusPoll(); }
      if (name === 'inbox') { syncSmsTabs(); loadMessages(); }
      if (name === 'keepalive' || name === 'settings') kaLoadStatus();
      if (name === 'keepalive') stLoadStatus();
      if (name === 'sim') { esimLoadStatus(); loadStatus(); startStatusPoll(); }
      if (name === 'push') { for (var i = 0; i < 5; i++) { toggleChannel(i); updateTypeHint(i); } setupChannels(); parseFwdRules(); renderRules(); }
      if (name === 'atterm') bindAtTerminal();
    }
    function activateNav(name) {
      document.querySelectorAll('.sidebar-nav a').forEach(function(a) { a.classList.remove('active'); a.removeAttribute('aria-current'); });
      var a = document.querySelector('.sidebar-nav a[data-panel="' + name + '"]');
      if (a) { a.classList.add('active'); a.setAttribute('aria-current', 'page'); }
    }
    function normalizePanelName(name) {
      name = String(name || '').replace(/^#/, '');
      if (name === 'diagnose') return 'settings';  // 旧诊断入口合并到系统设置，保留书签兼容。
      return ['overview', 'sim', 'inbox', 'push', 'atterm', 'log', 'keepalive', 'settings'].indexOf(name) >= 0 ? name : 'overview';
    }
    function panelActive(name) { return currentPanel === name; }
    function panelFromHash() {
      return normalizePanelName(decodeURIComponent((location.hash || '').slice(1)));
    }
    function switchPanel(name) {
      name = normalizePanelName(name);
      var seq = ++panelSeq;
      currentPanel = name;
      var host = document.getElementById('panelHost');
      cleanupPanelRuntime();
      if (panelFetchCtrl) { try { panelFetchCtrl.abort(); } catch (e) {} panelFetchCtrl = null; }
      function stale() { return seq !== panelSeq || currentPanel !== name; }
      activateNav(name);
      // 概览通过 /status 获取实时数据，日志和终端无需下载配置；收件箱需要设备时区。
      var configReady = ['overview', 'log', 'atterm'].indexOf(name) >= 0 ? Promise.resolve() : ensureConfig(false);
      if (loadedPanels[name]) {
        configReady.then(function() {
          if (stale()) return;
          host.innerHTML = renderConfigTemplate(loadedPanels[name]);
          var cachedPanel = document.getElementById('panel-' + name);
          if (cachedPanel) cachedPanel.classList.add('active');
          panelHook(name);
        }).catch(function(e) {
          if (!stale()) { host.innerHTML = ''; showToast('页面加载失败: ' + String(e), 'err'); }
        });
        return;
      }
      host.innerHTML = '<div class="msg-empty">加载中...</div>';
      var ctrl = window.AbortController ? new AbortController() : null;
      panelFetchCtrl = ctrl;
      // 模板与配置同时请求，带资源版本号的静态模板允许浏览器缓存。
      var opt = { cache: 'default' };
      if (ctrl) opt.signal = ctrl.signal;
      var templateReady = fetch('/ui?panel=' + encodeURIComponent(name) + '&v=' + encodeURIComponent(WEB_ASSET_HASH), opt).then(function(r){
          if (!r.ok) throw new Error('panel ' + r.status);
          return r.text();
      });
      Promise.all([configReady, templateReady]).then(function(results) {
        var html = results[1];
        if (stale() || html == null) return;
        if (panelFetchCtrl === ctrl) panelFetchCtrl = null;
        loadedPanels[name] = html;
        host.innerHTML = renderConfigTemplate(html);
        var p = document.getElementById('panel-' + name);
        if (p) p.classList.add('active');
        panelHook(name);
      }).catch(function(e) {
        if (panelFetchCtrl === ctrl) panelFetchCtrl = null;
        if (stale() || (e && e.name === 'AbortError')) return;
        host.innerHTML = ''; showToast('页面加载失败: ' + String(e), 'err');
      });
    }
    document.querySelectorAll('.sidebar-nav a').forEach(function(a) {
      a.addEventListener('click', function() {
        var name = normalizePanelName(this.dataset.panel);
        if (location.hash === '#' + name) switchPanel(name);
        else location.hash = name;
      });
    });
    window.addEventListener('hashchange', function() { switchPanel(panelFromHash()); });

    // ---- Push Channel JS ----
    function toggleChannel(idx) {
      var ch = document.getElementById('channel' + idx);
      var cb = document.getElementById('push' + idx + 'en');
      if (!ch || !cb) return;
      if (cb.checked) {
        ch.classList.add('enabled');
        ch.classList.remove('folded');
        ch.dataset.configured = '1';
      } else {
        ch.classList.remove('enabled');
        ch.classList.add('folded');
      }
      updateChannelFoldText(idx);
    }
    function updateChannelFoldText(idx) {
      var ch = document.getElementById('channel' + idx);
      var btn = document.getElementById('foldBtn' + idx);
      if (!ch || !btn) return;
      btn.textContent = ch.classList.contains('folded') ? '展开' : '收起';
    }
    function toggleChannelBody(idx) {
      var ch = document.getElementById('channel' + idx);
      if (!ch) return;
      ch.classList.toggle('folded');
      updateChannelFoldText(idx);
    }
    function deleteChannel(idx) {
      var ch = document.getElementById('channel' + idx);
      var form = document.getElementById('mainForm3');
      if (!ch || !form) return;
      var nameEl = form.querySelector('[name="push' + idx + 'name"]');
      var displayName = nameEl && nameEl.value.trim() ? nameEl.value.trim() : ('通道' + (idx + 1));
      if (!confirm('确定删除“' + displayName + '”？\n\n保存后会清空 URL、密钥和高级参数；引用该通道的转发规则不会自动删除。')) return;

      var enabled = document.getElementById('push' + idx + 'en');
      if (enabled) enabled.checked = false;
      if (nameEl) nameEl.value = '通道' + (idx + 1);
      var type = document.getElementById('push' + idx + 'type');
      if (type) type.value = '1';
      ['url', 'key1', 'key2'].forEach(function(prefix) {
        var el = document.getElementById(prefix + idx);
        if (el) el.value = '';
      });
      var body = form.querySelector('[name="push' + idx + 'body"]');
      if (body) body.value = '';
      for (var slot = 1; slot <= 2; slot++) {
        var keep = document.getElementById('key' + slot + 'Keep' + idx);
        if (keep) { keep.value = '0'; keep.dataset.saved = '0'; }
        var clear = form.querySelector('[name="push' + idx + 'key' + slot + 'Clear"]');
        if (clear) clear.checked = false;
        var clearWrap = document.getElementById('key' + slot + 'ClearWrap' + idx);
        var savedHint = document.getElementById('key' + slot + 'SavedHint' + idx);
        if (clearWrap) clearWrap.style.display = 'none';
        if (savedHint) savedHint.style.display = 'none';
      }
      var barkBox = document.getElementById('barkParams' + idx);
      if (barkBox) barkBox.querySelectorAll('input,select').forEach(function(el) { el.value = ''; });
      var barkOther = document.getElementById('bark_other' + idx);
      if (barkOther) barkOther.value = '';
      var barkAdvanced = document.getElementById('barkAdvanced' + idx);
      if (barkAdvanced) barkAdvanced.open = false;
      var result = document.getElementById('pushTestResult' + idx);
      if (result) { result.className = 'result-box'; result.textContent = ''; }

      var marker = form.querySelector('[name="push' + idx + 'delete"]');
      if (!marker) {
        marker = document.createElement('input');
        marker.type = 'hidden';
        marker.name = 'push' + idx + 'delete';
        form.appendChild(marker);
      }
      marker.value = '1';
      ch.dataset.configured = '0';
      ch.classList.remove('enabled');
      ch.classList.add('folded');
      ch.style.display = 'none';
      updateChannelSummary(idx);
      updateChannelFoldText(idx);
      updateAddBtn();
      showToast('已标记删除，点击“保存推送通道”后生效', 'ok');
    }
    var barkKeys = ['subtitle','group','level','sound','badge','ttl','icon','image','url','copy','autoCopy','isArchive','call','action','id'];
    function barkDecode(v) {
      try { return decodeURIComponent(String(v || '').replace(/\+/g, ' ')); } catch (e) { return String(v || ''); }
    }
    function barkEncode(v) { return encodeURIComponent(String(v || '')); }
    function parseParamString(raw) {
      var out = {}, extra = [];
      String(raw || '').replace(/^\?+/, '').split(/[&\n]/).forEach(function(part) {
        part = part.trim();
        if (!part) return;
        var p = part.indexOf('='), k = barkDecode(p < 0 ? part : part.slice(0, p)).trim();
        if (!k) return;
        var v = p < 0 ? '1' : barkDecode(part.slice(p + 1));
        if (barkKeys.indexOf(k) >= 0) out[k] = v;
        else if (['title','body','device_key','device_keys'].indexOf(k) < 0) extra.push(barkEncode(k) + '=' + barkEncode(v));
      });
      out._other = extra.join('&');
      return out;
    }
    function loadBarkParams(idx) {
      var key2 = document.getElementById('key2' + idx);
      var box = document.getElementById('barkParams' + idx);
      if (!key2 || !box) return;
      var params = parseParamString(key2.value);
      barkKeys.forEach(function(k) {
        var el = box.querySelector('[data-bark-key="' + k + '"]');
        if (el) el.value = params[k] || '';
      });
      var other = document.getElementById('bark_other' + idx);
      if (other) other.value = params._other || '';
      updateBarkSummary(idx);
    }
    function updateBarkSummary(idx) {
      var key2 = document.getElementById('key2' + idx);
      var summary = document.getElementById('barkSummary' + idx);
      if (!key2 || !summary) return;
      var params = parseParamString(key2.value);
      var items = [];
      ['group','level','sound','copy'].forEach(function(k) { if (params[k]) items.push(k + '=' + params[k]); });
      if (params._other) items.push('其它');
      summary.textContent = items.length ? items.slice(0, 4).join(' · ') : '未配置';
    }
    function serializeBarkParams(idx) {
      var key2 = document.getElementById('key2' + idx);
      var box = document.getElementById('barkParams' + idx);
      if (!key2 || !box) return;
      var parts = [];
      barkKeys.forEach(function(k) {
        var el = box.querySelector('[data-bark-key="' + k + '"]');
        var v = el ? String(el.value || '').trim() : '';
        if (v) parts.push(barkEncode(k) + '=' + barkEncode(v));
      });
      var other = document.getElementById('bark_other' + idx);
      if (other && other.value.trim()) parts.push(other.value.trim().replace(/^[?&]+/, ''));
      key2.value = parts.join('&');
      updateBarkSummary(idx);
    }
    function bindBarkParams(idx) {
      var box = document.getElementById('barkParams' + idx);
      if (!box || box.dataset.bound) return;
      box.dataset.bound = '1';
      box.querySelectorAll('input,select').forEach(function(el) {
        el.addEventListener('input', function(){ serializeBarkParams(idx); });
        el.addEventListener('change', function(){ serializeBarkParams(idx); });
      });
    }
    function serializeAllBarkParams() {
      for (var i = 0; i < 5; i++) {
        var sel = document.getElementById('push' + i + 'type');
        if (sel && parseInt(sel.value) === 2) serializeBarkParams(i);
      }
    }
    // 折叠状态下也能看出通道是什么：header 显示"名称 · 类型"摘要
    function pushTypeLabel(t) {
      var m = {1:'POST JSON',2:'Bark',3:'GET',4:'钉钉',5:'PushPlus',6:'Server酱',7:'自定义',8:'飞书',9:'Gotify',10:'Telegram'};
      return m[t] || '';
    }
    function updateChannelSummary(idx) {
      var el = document.getElementById('chsum' + idx);
      if (!el) return;
      var nameEl = document.querySelector('[name="push' + idx + 'name"]');
      var sel = document.getElementById('push' + idx + 'type');
      var name = nameEl ? nameEl.value.trim() : '';
      var t = sel ? pushTypeLabel(parseInt(sel.value)) : '';
      if (name === '通道' + (idx + 1)) name = '';  // 默认名不重复显示
      el.textContent = [name, t].filter(Boolean).join(' · ');
    }
    // 转发规则里按真实通道名显示（回退"通道N"）
    function chanName(n) {
      var arr = (webConfig && webConfig.pushChannels) || [];
      var ch = arr[n - 1] || {};
      return (ch.name || '').trim() || ('通道' + n);
    }
    function updateTypeHint(idx) {
      var sel = document.getElementById('push' + idx + 'type');
      var hint = document.getElementById('hint' + idx);
      var extra = document.getElementById('extra' + idx);
      var custom = document.getElementById('custom' + idx);
      if (!sel || !hint || !extra || !custom) return;
      var type = parseInt(sel.value);
      setPushKeyInputTypes(idx, type);
      syncPushKeyKeepState(idx, type);
      updateChannelSummary(idx);
      var bp = document.getElementById('barkParams' + idx);
      var ba = document.getElementById('barkAdvanced' + idx);
      extra.style.display = 'none'; custom.style.display = 'none';
      document.getElementById('key1label' + idx).innerText = '参数 1';
      document.getElementById('key2label' + idx).innerText = '参数 2';
      document.getElementById('urllabel' + idx).innerText = '推送URL/Webhook';
      document.getElementById('url' + idx).placeholder = 'http://your-server.com/api 或 webhook地址';
      document.getElementById('key1' + idx).placeholder = '';
      document.getElementById('key2' + idx).placeholder = '';
      var kg = document.getElementById('key2group' + idx);
      if (kg) kg.style.display = 'none';
      if (bp) bp.style.display = '';
      if (ba) ba.style.display = 'none';
      if (type == 1) hint.innerHTML = 'POST JSON<br>{"sender":"+447700900123","receiver":"+447700900456","message":"...","timestamp":"2026-01-01 12:00:00"}';
      else if (type == 2) { hint.innerHTML = 'Bark (iOS)<br>URL 留空使用 https://api.day.app；自建填服务器根地址，设备端发送到 /push。'; extra.style.display='block'; if(kg)kg.style.display='none'; if(ba)ba.style.display='block'; document.getElementById('urllabel'+idx).innerText='Bark 服务器 URL'; document.getElementById('url'+idx).placeholder='留空=官方服务；自建=https://bark.example.com'; document.getElementById('key1label'+idx).innerText='Device Key'; document.getElementById('key1'+idx).placeholder='Bark App 中显示的 key'; bindBarkParams(idx); loadBarkParams(idx); serializeBarkParams(idx); }
      else if (type == 3) hint.innerHTML = 'GET 请求<br>URL?sender=xxx&receiver=xxx&message=xxx&timestamp=xxx';
      else if (type == 4) { hint.innerHTML = '钉钉机器人<br>填写 Webhook 地址，加签需填 Secret'; extra.style.display='block'; document.getElementById('key1label'+idx).innerText='Secret（加签密钥，可选）'; document.getElementById('key1'+idx).placeholder='SEC...'; }
      else if (type == 5) { hint.innerHTML = 'PushPlus<br>填写 Token，URL 留空使用默认'; extra.style.display='block'; document.getElementById('key1label'+idx).innerText='Token'; document.getElementById('key1'+idx).placeholder='pushplus token'; if(kg)kg.style.display='block'; document.getElementById('key2label'+idx).innerText='发送渠道'; document.getElementById('key2'+idx).placeholder='wechat / extension / app'; }
      else if (type == 6) { hint.innerHTML = 'Server酱<br>填写 SendKey，URL 留空使用默认'; extra.style.display='block'; document.getElementById('key1label'+idx).innerText='SendKey'; document.getElementById('key1'+idx).placeholder='SCT...'; }
      else if (type == 7) { hint.innerHTML = '自定义模板<br>使用 {sender} {receiver} {local_number} {message} {timestamp} 占位符'; custom.style.display='block'; }
      else if (type == 8) { hint.innerHTML = '飞书机器人<br>填写 Webhook 地址，签名验证需填 Secret'; extra.style.display='block'; document.getElementById('key1label'+idx).innerText='Secret（签名密钥，可选）'; document.getElementById('key1'+idx).placeholder='飞书签名密钥'; }
      else if (type == 9) { hint.innerHTML = 'Gotify<br>填写服务器地址 + 应用 Token'; extra.style.display='block'; document.getElementById('key1label'+idx).innerText='Token（应用 Token）'; document.getElementById('key1'+idx).placeholder='A...'; }
      else if (type == 10) { hint.innerHTML = 'Telegram Bot<br>Chat ID（参数1）+ Bot Token（参数2）'; extra.style.display='block'; document.getElementById('key1label'+idx).innerText='Chat ID'; document.getElementById('key1'+idx).placeholder='123456789'; if(kg)kg.style.display='block'; document.getElementById('key2label'+idx).innerText='Bot Token'; document.getElementById('key2'+idx).placeholder='12345678:ABC...'; }
    }
    // ---- 推送通道：只显示已启用，其余由"添加推送通道"逐个展开 ----
    function setupChannels() {
      for (var i = 0; i < 5; i++) {
        var ch = document.getElementById('channel' + i), en = document.getElementById('push' + i + 'en');
        if (ch && en && ch.dataset.configured !== '1' && !en.checked) ch.style.display = 'none';
        updateChannelFoldText(i);
      }
      var form = document.getElementById('mainForm3');
      if (form && !form.dataset.barkSubmitBound) {
        form.dataset.barkSubmitBound = '1';
        form.addEventListener('submit', serializeAllBarkParams);
      }
      updateAddBtn();
    }
    function updateAddBtn() {
      var btn = document.getElementById('addChannelBtn'); if (!btn) return;
      var hidden = 0;
      for (var i = 0; i < 5; i++) { var ch = document.getElementById('channel' + i); if (ch && ch.style.display === 'none') hidden++; }
      btn.style.display = hidden > 0 ? '' : 'none';
    }
    function addChannel() {
      for (var i = 0; i < 5; i++) {
        var ch = document.getElementById('channel' + i);
        if (ch && ch.style.display === 'none') {
          var form = document.getElementById('mainForm3');
          var marker = form ? form.querySelector('[name="push' + i + 'delete"]') : null;
          if (marker) marker.remove();
          ch.style.display = '';
          ch.dataset.configured = '1';
          ch.classList.remove('folded');
          var en = document.getElementById('push' + i + 'en');
          if (en) { en.checked = true; toggleChannel(i); }
          updateTypeHint(i);
          updateChannelFoldText(i);
          updateAddBtn();
          return;
        }
      }
    }
    // ---- Push Channel Test ----
    var pushTestTimers = {}, pushTestBtns = {};
    function pushTestDone(idx) {
      var b = pushTestBtns[idx];
      if (b) b.disabled = false;
    }
    function pollTestPush(idx) {
      if (pushTestTimers[idx]) clearTimeout(pushTestTimers[idx]);
      fetch('/testpush?action=status&ch=' + idx + '&_=' + Date.now(), { cache: 'no-store' }).then(jsonOrThrow).then(function(d) {
        var r = document.getElementById('pushTestResult' + idx);
        if (!r) return;
        if (d.queued || d.running) {
          setResult(r, 'result-box result-loading', d.message || '测试推送后台执行中...');
          pushTestTimers[idx] = setTimeout(function(){ pollTestPush(idx); }, 3000);
          return;
        }
        pushTestDone(idx);
        setResult(r, 'result-box ' + (d.success ? 'result-success' : 'result-error'), d.message || (d.success ? '测试推送已发送' : '测试推送失败'));
      }).catch(function(e){
        pushTestDone(idx);
        var r = document.getElementById('pushTestResult' + idx);
        if (!r) return;
        setResult(r, 'result-box result-error', '状态查询失败: ' + e);
      });
    }
    function testPush(idx, btn) {
      if (btn) { pushTestBtns[idx] = btn; btn.disabled = true; }  // 测试期间防重复点击
      var r = document.getElementById('pushTestResult' + idx);
      setResult(r, 'result-box result-loading', '测试推送已提交（请先保存配置）...');
      csrfFetch('/testpush?ch=' + idx, { method: 'POST', cache: 'no-store' }).then(jsonOrThrow).then(function(d) {
        if (d.success && d.queued) {
          setResult(r, 'result-box result-loading', d.message || '后台测试推送中...');
          pollTestPush(idx);
        } else {
          pushTestDone(idx);
          setResult(r, 'result-box ' + (d.success ? 'result-success' : 'result-error'), d.message || (d.success ? '测试推送已发送' : '任务启动失败'));
        }
      }).catch(function(e){ pushTestDone(idx); setResult(r, 'result-box result-error', '请求失败: ' + e); });
    }

    // ---- USSD ----
    function sendUssd() {
      var code = document.getElementById('ussdCode').value.trim();
      if (!code) { showToast('请输入 USSD 查询码', 'err'); return; }
      var r = document.getElementById('ussdResult');
      setResult(r, 'result-box result-loading', '查询中（最长约 20 秒）...');
      csrfFetch('/ussd?code=' + encodeURIComponent(code), { method: 'POST', cache: 'no-store' }).then(jsonOrThrow).then(function(d) {
        setResult(r, 'result-box ' + (d.success ? 'result-info' : 'result-error'), d.message || '(无响应)');
      }).catch(function(e){ setResult(r, 'result-box result-error', '请求失败: ' + e); });
    }

    // ---- Send SMS ----
    function updateCount(el) { var c = document.getElementById('charCount'); if (c && el) c.textContent = el.value.length; }
    // ---- 发短信弹窗 ----
    function openSmsModal() {
      var modal = document.getElementById('smsModal'), phone = document.getElementById('smsPhone');
      if (!modal || !phone) return;
      var r = document.getElementById('smsSendResult');
      if (r) { setResult(r, 'result-box', ''); }
      modal.classList.add('show');
      phone.focus();
    }
    function closeSmsModal() {
      var modal = document.getElementById('smsModal');
      if (modal) modal.classList.remove('show');
    }
    function sendSmsModal() {
      var phoneEl = document.getElementById('smsPhone'), contentEl = document.getElementById('smsContent');
      var r = document.getElementById('smsSendResult');
      if (!phoneEl || !contentEl || !r) return;
      var phone = phoneEl.value.trim();
      var content = contentEl.value;
      if (!phone) { setResult(r, 'result-box result-error', '请输入目标号码'); return; }
      if (!content.trim()) { setResult(r, 'result-box result-error', '请输入短信内容'); return; }
      var btn = document.getElementById('smsSendBtn'); btn.disabled = true;
      setResult(r, 'result-box result-loading', '提交中...');
      var body = 'phone=' + encodeURIComponent(phone) + '&content=' + encodeURIComponent(content);
      csrfFetch('/sendsms', { method: 'POST', cache: 'no-store', headers: { 'Content-Type': 'application/x-www-form-urlencoded' }, body: body })
        .then(jsonOrThrow).then(function(d) {
          btn.disabled = false;
          setResult(r, 'result-box ' + (d.success ? 'result-success' : 'result-error'), d.message);
          if (d.success) {
            var cur = document.getElementById('smsContent');
            if (cur) { cur.value = ''; updateCount(cur); }
            loadStatus();
            if (smsBox === 'sent') setTimeout(loadMessages, 1200);
            setTimeout(closeSmsModal, 1000);
          }
        }).catch(function(e){ btn.disabled = false; setResult(r, 'result-box result-error', '请求失败: ' + e); });
    }

    // ---- Cellular HTTP payload traffic ----
    var pingPollTimer = null;
    function doPing(){
      var b=document.getElementById('pingBtn'),r=document.getElementById('pingResult');
      var u=document.getElementById('pingUrl');
      if(!b||!r||!u)return;
      var url=(u.value||'').trim();
      b.disabled=true;b.textContent='...';
      setResult(r, 'result-box result-loading', '提交 payload 下载任务...');
      csrfFetch('/ping',{method:'POST',cache:'no-store',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'url='+encodeURIComponent(url)}).then(jsonOrThrow).then(function(d){
        if(d.success && d.running){ setResult(r, 'result-box result-loading', '后台下载 payload 中（会短暂开启蜂窝数据）...'); pollPingStatus(); }
        else{ b.disabled=false;b.textContent='下载 payload'; setResult(r, 'result-box result-error', d.message||'任务启动失败'); }
      }).catch(function(e){b.disabled=false;b.textContent='下载 payload';setResult(r, 'result-box result-error', '请求失败: '+e);});
    }
    function pollPingStatus(){
      if(pingPollTimer) clearTimeout(pingPollTimer);
      fetch('/ping?action=status&_=' + Date.now(), {cache:'no-store'}).then(jsonOrThrow).then(function(d){
        var b=document.getElementById('pingBtn'),r=document.getElementById('pingResult');
        if(!b||!r)return;
        if(d.running){
          setResult(r, 'result-box result-loading', '正在通过蜂窝网络下载 payload（后台执行，可刷新网页）...');
          pingPollTimer=setTimeout(pollPingStatus,1000);
          return;
        }
        b.disabled=false;b.textContent='下载 payload';
        if(d.success){setResult(r, 'result-box result-success', 'payload 下载完成 — '+(d.message||'完成'));}
        else{setResult(r, 'result-box result-error', 'payload 下载失败 — '+(d.message||'无结果'));}
      }).catch(function(e){
        var b=document.getElementById('pingBtn'),r=document.getElementById('pingResult');
        if(!b||!r)return;
        b.disabled=false;b.textContent='下载 payload';setResult(r, 'result-box result-error', '状态查询失败: '+e);
      });
    }

    // ---- WiFi Control ----
    function wifiRestart(){
      if(!confirm('确定要重启WiFi吗？网页将暂时不可用。'))return;
      var r=document.getElementById('wifiResult');
      setResult(r, 'result-box result-loading', 'WiFi 重启中（约5秒）...');
      csrfFetch('/wifi?action=restart',{method:'POST',cache:'no-store'}).then(jsonOrThrow).then(function(d){
        setResult(r, d.success?'result-box result-success':'result-box result-error', d.message);
      }).catch(function(e){setResult(r, 'result-box result-error', '请求失败: '+e);});
    }

    // ---- Flight Mode ----
    function queryFlightMode(){
      var r=document.getElementById('flightResult');
      setResult(r, 'result-box result-loading', '查询中...');
      fetch('/flight?action=query',{cache:'no-store'}).then(jsonOrThrow).then(function(d){
        if(d.success){setResult(r, 'result-box result-info', d.message);}
        else{setResult(r, 'result-box result-error', '查询失败: '+d.message);}
      }).catch(function(e){setResult(r, 'result-box result-error', '请求失败: '+e);});
    }
    function toggleFlightMode(){
      if(!confirm('确定要切换飞行模式吗？'))return;
      var b=document.getElementById('flightBtn'),r=document.getElementById('flightResult');
      b.disabled=true;setResult(r, 'result-box result-loading', '切换中...');
      csrfFetch('/flight?action=toggle',{method:'POST',cache:'no-store'}).then(jsonOrThrow).then(function(d){
        b.disabled=false;
        if(d.success){setResult(r, 'result-box result-success', d.message);}
        else{setResult(r, 'result-box result-error', '切换失败: '+d.message);}
      }).catch(function(e){b.disabled=false;setResult(r, 'result-box result-error', '请求失败: '+e);});
    }

    // ---- NTP 立即校时 ----
    function ntpSync(){
      var b=document.getElementById('ntpBtn'),r=document.getElementById('ntpResult');
      if(b){b.disabled=true;}
      setResult(r, 'result-box result-loading', '正在向 NTP 服务器校时...');
      csrfFetch('/ntp',{method:'POST',cache:'no-store'}).then(jsonOrThrow).then(function(d){
        setResult(r, 'result-box '+(d.success?'result-success':'result-error'), (d.message||'')+(d.nowLocal?('　当前：'+d.nowLocal):''));
      }).catch(function(e){setResult(r, 'result-box result-error', '请求失败: '+e);})
        .finally(function(){if(b)b.disabled=false;});
    }

    // ---- Modem Control ----
    function modemAction(action){
      var names={'restart':'软重启','hardreset':'硬重启'};
      var name=names[action]||action;
      var resultEl=document.getElementById('modemRstResult');   // 仅 restart/hardreset 调用本函数
      if(action==='hardreset'){
        if(!confirm('硬重启将断电重启模组，确定继续？'))return;
        setResult(resultEl, 'result-box result-loading', '硬重启中（约10秒）...');
        csrfFetch('/modem?action=hardreset',{method:'POST',cache:'no-store'}).then(jsonOrThrow).then(function(d){
          setResult(resultEl, 'result-box result-success', d.message+' — 稍后请手动查询信号确认恢复');
        }).catch(function(e){setResult(resultEl, 'result-box result-error', '请求失败: '+e);});
        return;
      }
      setResult(resultEl, 'result-box result-loading', name+'中...');
      csrfFetch('/modem?action='+action,{method:'POST',cache:'no-store'}).then(jsonOrThrow).then(function(d){
        if(d.success){
          setResult(resultEl, 'result-box result-success', name+'成功: '+d.message);
        }
        else{setResult(resultEl, 'result-box result-error', name+'失败: '+d.message);}
      }).catch(function(e){setResult(resultEl, 'result-box result-error', '请求失败: '+e);});
    }

    // ---- AT Terminal ----
    function atTime(){var d=new Date();return new Date(d.getTime()-d.getTimezoneOffset()*60000).toISOString().slice(11,19);}
    function addLog(msg,type){
      type=type||'resp';var log=document.getElementById('atLog'),div=document.createElement('div'),b=document.createElement('b');
      if(!log)return;
      var ts=document.createElement('span');ts.className='at-ts';ts.textContent='['+atTime()+'] ';
      if(type==='user'){b.style.color='#fff';b.textContent='> ';}
      else if(type==='error'){b.style.color='#f44336';b.textContent='! ';}
      else{b.style.color='#50e3c2';b.textContent='';}
      div.appendChild(ts);div.appendChild(b);div.appendChild(document.createTextNode(msg));
      log.appendChild(div);log.scrollTop=log.scrollHeight;
    }
    var atHistory=[],atHistPos=-1,atDraft='';
    function sendAT(){
      var inp=document.getElementById('atCmd');if(!inp)return;var cmd=inp.value.trim();if(!cmd)return;
      var btn=document.getElementById('atBtn');
      if(btn&&btn.disabled)return;  // 上一条还在执行(含快捷指令入口)，避免并发 /at 请求堆积拖垮 httpd
      if(atHistory[atHistory.length-1]!==cmd){atHistory.push(cmd);if(atHistory.length>30)atHistory.shift();}
      atHistPos=-1;atDraft='';
      btn.disabled=true;btn.textContent='...';
      addLog(cmd,'user');inp.value='';
      csrfFetch('/at?cmd='+encodeURIComponent(cmd), { method: 'POST', cache: 'no-store' }).then(jsonOrThrow).then(function(d){
        addLog(d.message,d.success?'resp':'error');
      }).catch(function(e){addLog('网络错误: '+e,'error')}).finally(function(){btn.disabled=false;btn.textContent='发送';});
    }
    function atQuick(cmd){
      var inp=document.getElementById('atCmd');if(!inp)return;
      var btn=document.getElementById('atBtn');
      if(btn&&btn.disabled)return;  // 上一条在途：不覆盖用户草稿，sendAT 反正也会拒发
      inp.value=cmd;sendAT();
    }
    function clearATLog(){var l=document.getElementById('atLog');if(!l)return;l.innerHTML='';addLog('日志已清空','resp');}
    function bindAtTerminal(){
      var el = document.getElementById('atCmd');
      if (!el || el.dataset.bound) return;
      el.dataset.bound = '1';
      el.addEventListener('keydown',function(e){
        if(e.key==='Enter'){sendAT();return;}
        // ↑/↓ 翻阅历史命令(常用调试指令不用反复输入)；开始翻阅时暂存未发送的草稿，翻过头恢复
        if(e.key==='ArrowUp'||e.key==='ArrowDown'){
          if(!atHistory.length)return;
          e.preventDefault();
          if(e.key==='ArrowUp'){
            if(atHistPos<0){atDraft=el.value;atHistPos=atHistory.length-1;}
            else atHistPos=Math.max(0,atHistPos-1);
          }else{
            if(atHistPos<0)return;  // 没在翻历史，不动用户正在输入的内容
            atHistPos+=1;
          }
          if(atHistPos>=atHistory.length){atHistPos=-1;el.value=atDraft;return;}
          el.value=atHistory[atHistPos];
        }
      });
    }

    // ---- Log Viewer (进入页/手动刷新重放保留日志，自动刷新只追新增) ----
    var logTimer = null, logSince = 0, logLines = [], logLoading = false, logReqSeq = 0;
    function startLogPoll() {
      if (logTimer) return;
      logTimer = setInterval(refreshLog, 2000);
    }
    function stopLogPoll() {
      if (logTimer) { clearInterval(logTimer); logTimer = null; }
    }
    function toggleLogAuto() {
      var auto = document.getElementById('logAuto');
      if (auto && auto.checked) startLogPoll();
      else stopLogPoll();
    }
    function setLogStatus(text) {
      var s = document.getElementById('logStatus');
      if (s) s.textContent = text || '';
    }
    function logNearBottom(el) {
      return el.scrollHeight - el.scrollTop - el.clientHeight < 48;
    }
    function renderLogView(emptyText) {
      var el = document.getElementById('logView');
      if (!el) return;
      var stick = logNearBottom(el);  // 用户上翻查看历史时，自动刷新不把滚动条拖回底部
      if (!logLines.length) {
        el.textContent = emptyText == null ? '(暂无日志)' : emptyText;
      } else {
        // 先转义再拼接高亮 span，无注入风险
        el.innerHTML = logLines.map(function(l) {
          var cls = /失败|错误|超时|异常|error|fail/i.test(l) ? ' err'
                  : (/重试|警告|warn|降级|忽略/i.test(l) ? ' warn' : '');
          return '<span class="log-line' + cls + '">' + htmlEsc(l) + '</span>';
        }).join('\n');
      }
      if (stick) el.scrollTop = el.scrollHeight;  // 只有原本就在底部时才跟随
    }
    function copyLogAll(btn) { copyText(logLines.join('\n'), btn); }
    function loadPrevLog(btn) {
      var el = document.getElementById('prevLogView');
      if (!el) return;
      if (btn) btn.disabled = true;
      el.textContent = '加载中...';
      fetch('/prevlog?_=' + Date.now(), { cache: 'no-store' }).then(textOrThrow).then(function(t) {
        el.textContent = t || '（空）';
      }).catch(function() {
        el.textContent = ''; showToast('无法获取上次日志', 'err');
      }).finally(function() { if (btn) btn.disabled = false; });
    }
    function clearCoredump(btn) {
      if (!confirm('清除设备中保存的崩溃转储？已下载的文件不受影响。')) return;
      if (btn) btn.disabled = true;
      csrfFetch('/coredump/clear', { method: 'POST', cache: 'no-store' }).then(jsonOrThrow).then(function(d) {
        showToast(d.message || (d.success ? '已清除' : '清除失败'), d.success ? 'ok' : 'err');
      }).catch(function(e) {
        showToast('清除崩溃转储失败: ' + e, 'err');
      }).finally(function() { if (btn) btn.disabled = false; });
    }
    function initLogPanel() {
      reloadLog();
      var auto = document.getElementById('logAuto');
      if (!auto || auto.checked) startLogPoll();
      else stopLogPoll();
    }
    function clearLogUI() {
      logLines = [];
      renderLogView('');
      setLogStatus('共 0 条');
      showToast('已清空显示，之后只显示新日志', 'ok');
    }
    function reloadLog() {
      logLines = [];
      logSince = 0;
      renderLogView('加载中...');
      refreshLog(true);
    }
    function refreshLog(fullReload) {
      fullReload = !!fullReload;
      if (!panelActive('log')) return;
      if (document.hidden && !fullReload) return;  // 后台标签页不轮询，省带宽与设备负载
      if (logLoading) return;
      var el = document.getElementById('logView');
      if (!el) return;
      var reqSince = fullReload ? 0 : logSince;
      logLoading = true;
      if (fullReload) setLogStatus('正在加载设备端保留日志...');
      // 挂死的请求会永久卡住 logLoading，2s 轮询从此空转：8s 后主动中断/放行
      var myReq = ++logReqSeq;
      var ctrl = window.AbortController ? new AbortController() : null;
      var opt = { cache: 'no-store' };
      if (ctrl) opt.signal = ctrl.signal;
      var timeoutId = setTimeout(function() {
        if (myReq !== logReqSeq) return;
        if (ctrl) ctrl.abort();
        else logLoading = false;
      }, 8000);
      fetch('/log?since=' + reqSince + '&_=' + Date.now(), opt).then(jsonOrThrow).then(function(d) {
        if (!panelActive('log')) return;
        if (!d || !Array.isArray(d.lines)) return;
        if (fullReload || d.seq < logSince) logLines = [];  // 重载/设备重启 -> 重置
        logSince = d.seq;
        if (d.lines.length) {
          logLines = logLines.concat(d.lines);
          if (logLines.length > 500) logLines = logLines.slice(logLines.length - 500);
          renderLogView();
        } else if (fullReload || el.textContent === '加载中...') {
          renderLogView('(暂无日志)');
        }
        setLogStatus('共 ' + logLines.length + ' 条');
      }).catch(function() {
        if (!panelActive('log')) return;
        if (fullReload || el.textContent === '加载中...') {
          renderLogView('');
          setLogStatus('共 0 条');
          showToast('日志请求失败', 'err');
        }
      }).finally(function() {
        clearTimeout(timeoutId);
        if (myReq === logReqSeq) logLoading = false;
      });
    }
    // ---- Keep-Alive (保号) ----
    var kaStatusSeq = 0;
    function kaLoadStatus() {
      var requestSeq = ++kaStatusSeq;
      var anchor = document.getElementById('kaForm') || document.getElementById('pingUrl');
      var fillForm = !document.getElementById('kaFormFlag');
      // 首次回填逐字段检查：请求在途期间已经修改的值由用户保留，其余字段正常加载。
      var before = {};
      ['kaEnabled', 'kaIntervalDays', 'kaAction', 'kaTarget', 'kaProfile', 'kaProfileSel', 'kaProfileCustom', 'kaUrl', 'pingUrl'].forEach(function(id) {
        var el = document.getElementById(id);
        if (el) before[id] = {el: el, value: id === 'kaEnabled' ? el.checked : el.value, edit: el._editVersion || 0};
      });
      function untouched(id) {
        var item = before[id], el = document.getElementById(id);
        return !!(item && item.el === el && item.edit === (el._editVersion || 0) && item.value === (id === 'kaEnabled' ? el.checked : el.value));
      }
      function fill(id, value) {
        if (!untouched(id) || (id !== 'pingUrl' && !fillForm)) return;
        if (id === 'kaEnabled') before[id].el.checked = !!value;
        else before[id].el.value = value == null ? '' : value;
      }
      fetch('/keepalive?action=status&_=' + Date.now(), {cache:'no-store'}).then(jsonOrThrow).then(function(d) {
        if (requestSeq !== kaStatusSeq || anchor !== (document.getElementById('kaForm') || document.getElementById('pingUrl'))) return;
        fill('kaEnabled', d.enabled);
        fill('kaIntervalDays', d.intervalDays);
        fill('kaAction', d.action);
        fill('kaTarget', d.target || '');
        if (fillForm && untouched('kaProfile') && untouched('kaProfileSel') && untouched('kaProfileCustom')) profInit('kaProfile', d.profile || '');
        var kaUrl = d.url || '';
        fill('kaUrl', kaUrl);
        fill('pingUrl', kaUrl);
        kaSyncHead();
        kaArmForm();  // 状态回填成功后才允许提交 kaForm，避免加载失败时点保存清掉已存保号配置
        var cd = document.getElementById('kaCountdown');
        if (!cd) return;
        if (!d.timeValid) cd.textContent = '时间未同步，倒计时暂不可用';
        else if (!d.lastTime) cd.textContent = '尚未建立基准日，启用后首次检查时建立';
        else cd.textContent = '上次 ' + (d.lastTimeLocal || '--').slice(0, 10) + ' · 约 ' + d.daysLeft + ' 天后';
      }).catch(function(){});
    }
    // 保号卡：启用状态与安全保存标志（与自定义任务 st* 同一套保护）
    // 启用状态只更新语义类；任务卡表面保持稳定，避免切换开关时整卡闪色。
    function applyCardEnabled(card, enabled) {
      if (!card) return;
      card.classList.toggle('enabled', enabled);
    }
    function kaSyncHead() {
      var en = document.getElementById('kaEnabled');
      applyCardEnabled(document.getElementById('kaCard'), !!(en && en.checked));
    }
    function kaArmForm() {
      if (document.getElementById('kaFormFlag')) return;
      var form = document.getElementById('kaForm');
      if (!form || !document.getElementById('kaCard')) return;
      var flag = document.createElement('input');
      flag.type = 'hidden'; flag.name = 'kaForm'; flag.value = '1'; flag.id = 'kaFormFlag';
      form.appendChild(flag);
    }
    var kaRunTimer = null;
    function kaPollRunStatus() {
      if (kaRunTimer) clearTimeout(kaRunTimer);
      fetch('/keepalive?action=status&_=' + Date.now(), {cache:'no-store'}).then(jsonOrThrow).then(function(d) {
        // 切走面板后停止轮询：否则请求在途时的 .then 会重臂定时器，
        // 轮询在其他面板上一直弹 toast，还会覆盖诊断页正在输入的 URL
        if (!panelActive('keepalive')) return;
        if (d.jobQueued || d.jobRunning) {
          showToast(d.jobMessage || '保号动作后台执行中…', 'loading');
          kaRunTimer = setTimeout(kaPollRunStatus, 1500);
          return;
        }
        if (d.jobDone) {
          showToast(d.jobMessage || (d.jobSuccess ? '保号动作已完成' : '保号动作失败'), d.jobSuccess ? 'ok' : 'err');
          kaLoadStatus();
        }
      }).catch(function(e){ if (panelActive('keepalive')) showToast('状态查询失败: ' + e, 'err'); });
    }
    function kaRun() {
      showToast('正在保存并提交保号任务…', 'loading');
      kaSaveForm().then(function(saved) {
        if (!saved) { showToast('保存失败，未执行', 'err'); return; }
        csrfFetch('/keepalive?action=run', {method:'POST', cache:'no-store'}).then(jsonOrThrow).then(function(d) {
          if (d.success && d.queued) { showToast(d.message || '保号动作已排队', 'loading'); kaPollRunStatus(); }
          else { showToast(d.message || '任务启动失败', 'err'); }
        }).catch(function(e){ showToast('请求失败: ' + e, 'err'); });
      }).catch(function(e){ showToast('保存失败: ' + e, 'err'); });
    }
    function kaReset() {
      if (!confirm('确定把保号基准日重置为今天？')) return;
      showToast('正在重置保号基准日…', 'loading');
      csrfFetch('/keepalive?action=reset', {method:'POST', cache:'no-store'}).then(jsonOrThrow).then(function(d) {
        showToast(d.message || (d.success ? '保号基准日已重置为今天' : '重置失败'), d.success === false ? 'err' : 'ok');
        kaLoadStatus();
      }).catch(function(e){ showToast('请求失败: ' + e, 'err'); });
    }

    // ---- eSIM Profile 下拉选项（来自 /esim 状态缓存，不触发读卡） ----
    var esimOptions = null;
    function profileOptionsFromProfiles(profiles) {
      return (Array.isArray(profiles) ? profiles : []).map(function(p) {
        var id = p.iccid || p.isdpAid || '';
        var label = (p.nickname || p.serviceProvider || p.profileName || '未命名') +
          (id.length > 4 ? '（…' + id.slice(-4) + '）' : '') + (p.state === 'enabled' ? ' · 当前启用' : '');
        return {v: id, t: label};
      }).filter(function(o){ return o.v; });
    }
    var esimOptionsReq = null;  // 在途请求去重：面板初始化会同时发起 7 次调用
    function loadEsimOptions(cb) {
      if (esimOptions) { cb(esimOptions); return; }
      if (!esimOptionsReq) {
        esimOptionsReq = fetch('/esim?action=status&_=' + Date.now(), {cache:'no-store'})
          .then(jsonOrThrow).then(function(d) {
            esimOptions = profileOptionsFromProfiles(d.profiles);
            return esimOptions;
          }).catch(function(){ return []; })
          .then(function(opts){ esimOptionsReq = null; return opts; });
      }
      esimOptionsReq.then(cb);
    }
    // 三件套约定：hiddenId(实际提交) / hiddenId+'Sel'(下拉) / hiddenId+'Custom'(手动输入)
    function profSelChange(hiddenId) {
      var sel = document.getElementById(hiddenId + 'Sel');
      var custom = document.getElementById(hiddenId + 'Custom');
      var hidden = document.getElementById(hiddenId);
      if (!sel || !hidden) return;
      var isCustom = sel.value === '__custom';
      if (custom) custom.style.display = isCustom ? '' : 'none';
      hidden.value = isCustom ? (custom ? custom.value.trim() : '') : sel.value;
    }
    function profInit(hiddenId, value) {
      var sel = document.getElementById(hiddenId + 'Sel');
      var custom = document.getElementById(hiddenId + 'Custom');
      var hidden = document.getElementById(hiddenId);
      if (!sel || !hidden) return;
      hidden.value = value || '';
      var beforeSel = sel.value, beforeCustom = custom ? custom.value : '', beforeHidden = hidden.value;
      var selEdit = sel._editVersion || 0, customEdit = custom ? custom._editVersion || 0 : 0;
      loadEsimOptions(function(options) {
        // 下拉选项请求晚返回时，不覆盖用户已选择的卡或手动输入。
        if (document.getElementById(hiddenId) !== hidden || hidden.value !== beforeHidden ||
            sel.value !== beforeSel || selEdit !== (sel._editVersion || 0) ||
            (custom && (custom.value !== beforeCustom || customEdit !== (custom._editVersion || 0)))) return;
        sel.innerHTML = '';
        function add(v, t) { var o = document.createElement('option'); o.value = v; o.textContent = t; sel.appendChild(o); }
        add('', '不切换（使用当前卡）');
        var matched = !value;
        options.forEach(function(o){ add(o.v, o.t); if (o.v === value) matched = true; });
        add('__custom', '手动输入 ICCID/别名…');
        sel.value = matched ? (value || '') : '__custom';
        if (!matched && custom) custom.value = value || '';
        profSelChange(hiddenId);
      });
    }

    // ---- 自定义定时任务（复用推送通道卡片样式） ----
    var ST_MAX = 6;
    var stTimer = null, stBuilt = false, stDirty = false, stRevision = 0;
    function stBuildCard(i) {
      var card = document.createElement('div');
      card.className = 'push-channel st-task';
      card.id = 'stTask' + i;
      card.style.display = 'none';
      card.innerHTML =
        '<div class="push-channel-header">' +
          '<label class="switch-inline"><input type="checkbox" class="switch-input" name="st' + i + 'En" id="st' + i + 'En" onchange="stSyncHead(' + i + ')"><span class="switch-slider"></span></label>' +
          '<label for="st' + i + 'En" class="label-inline">启用任务 ' + (i + 1) + '</label>' +
          '<span class="ch-summary" id="st' + i + 'Sum"></span>' +
          '<span class="schedule-tag" id="st' + i + 'Countdown" style="margin-left:auto;">--</span>' +
        '</div>' +
        '<div class="push-channel-body">' +
          '<div class="form-row">' +
            '<div class="form-group"><label>任务名称</label><input type="text" name="st' + i + 'Name" id="st' + i + 'Name" maxlength="32" placeholder="如 副卡月检" oninput="stSyncHead(' + i + ')"></div>' +
            '<div class="form-group"><label>周期（天）</label><input type="number" name="st' + i + 'Days" id="st' + i + 'Days" min="1" max="3650" value="30"></div>' +
          '</div>' +
          '<div class="form-row">' +
            '<div class="form-group"><label>动作</label><select name="st' + i + 'Act" id="st' + i + 'Act" onchange="stSyncAction(' + i + ')"><option value="0">推送自定义提醒</option><option value="1">蜂窝 HTTP 下载(ping)</option><option value="2">发送短信</option><option value="3">USSD 查询</option></select></div>' +
            '<div class="form-group"><label>目标 eSIM Profile</label><input type="hidden" name="st' + i + 'Prof" id="st' + i + 'Prof"><select id="st' + i + 'ProfSel" onchange="profSelChange(&quot;st' + i + 'Prof&quot;)"></select><input type="text" id="st' + i + 'ProfCustom" maxlength="64" placeholder="手动输入 ICCID/别名" style="display:none;margin-top:8px;" oninput="profSelChange(&quot;st' + i + 'Prof&quot;)"></div>' +
          '</div>' +
          '<div class="form-group"><label>目标（URL / 号码 / USSD 码；HTTP 留空用保号 URL）</label><input type="text" name="st' + i + 'Tgt" id="st' + i + 'Tgt" maxlength="128"></div>' +
          '<div class="form-group"><label>内容（推送 / 短信正文）</label><input type="text" name="st' + i + 'Pay" id="st' + i + 'Pay" maxlength="128" placeholder="如：记得给副卡充值"></div>' +
          '<div class="form-group"><label for="st' + i + 'Time">到期日发送时刻</label><input class="form-input datetime-input" type="time" name="st' + i + 'Time" id="st' + i + 'Time"><p class="form-hint">设备本地时间，留空则沿用间隔时长。</p></div>' +
          '<div id="st' + i + 'Health">' +
            '<label><input type="checkbox" name="st' + i + 'Sys" id="st' + i + 'Sys"> 检测系统短信组件状态</label><br>' +
            '<label><input type="checkbox" name="st' + i + 'Reply" id="st' + i + 'Reply"> 检测短信收发功能（等待匹配回复）</label>' +
            '<div class="form-row"><div class="form-group"><label for="st' + i + 'Sender">发件人正则</label><input type="text" class="form-input regex-input" name="st' + i + 'Sender" id="st' + i + 'Sender" maxlength="128" placeholder="如 ^10086$" spellcheck="false" autocapitalize="off" autocomplete="off"></div>' +
            '<div class="form-group"><label for="st' + i + 'Body">正文正则</label><input type="text" class="form-input regex-input" name="st' + i + 'Body" id="st' + i + 'Body" maxlength="128" placeholder="如 余额为.*元" spellcheck="false" autocapitalize="off" autocomplete="off"></div></div>' +
            '<div class="form-group"><label>回复超时（秒，5–3600）</label><input type="number" name="st' + i + 'Timeout" id="st' + i + 'Timeout" min="5" max="3600" value="300"></div>' +
            '<p class="form-hint">两个正则至少填写一个，任意一个匹配即成功（POSIX 扩展语法）。等待期间保持当前卡，结束后再切回；短信仍正常转发。首次启用只建立基准日。</p>' +
          '</div>' +
          '<div class="st-task-foot"><label><input type="checkbox" name="st' + i + 'Back" id="st' + i + 'Back" checked> 完成后切回原卡</label>' +
          '<span class="btn-row"><button type="button" class="btn btn-secondary btn-sm" onclick="stRun(' + i + ')">立即执行</button><button type="button" class="btn btn-secondary btn-sm" onclick="stResetBase(' + i + ')">基准日=今天</button><button type="button" class="btn btn-danger btn-sm" onclick="stRemove(' + i + ')">删除任务</button></span></div>' +
        '</div>';
      return card;
    }
    function stSyncAction(i) {
      var action = document.getElementById('st' + i + 'Act');
      var wrap = document.getElementById('st' + i + 'Health');
      if (!wrap || !action) return;
      var sms = action.value === '2';
      wrap.style.display = sms ? '' : 'none';
      if (!sms) ['Sys', 'Reply'].forEach(function(sfx) {
        var el = document.getElementById('st' + i + sfx); if (el) el.checked = false;
      });
    }
    function stBuildCards() {
      var wrap = document.getElementById('stTasks');
      if (!wrap || stBuilt) return;
      stBuilt = true;
      for (var i = 0; i < ST_MAX; i++) wrap.appendChild(stBuildCard(i));
    }
    function stShow(i, show) {
      var el = document.getElementById('stTask' + i);
      if (el) el.style.display = show ? '' : 'none';
      var visible = 0;
      for (var k = 0; k < ST_MAX; k++) { var c = document.getElementById('stTask' + k); if (c && c.style.display !== 'none') visible++; }
      var btn = document.getElementById('stAddBtn');
      if (btn) btn.style.display = visible >= ST_MAX ? 'none' : '';
      var hint = document.getElementById('stEmptyHint');
      if (hint) hint.style.display = visible ? 'none' : '';
      var form = document.getElementById('stForm');
      if (form) form.hidden = !visible && !stDirty;
    }
    function stAddTask() {
      if (!document.getElementById('stFormFlag')) return;
      for (var i = 0; i < ST_MAX; i++) {
        var el = document.getElementById('stTask' + i);
        if (el && el.style.display === 'none') {
          stDirty = true; stRevision++;
          var en = document.getElementById('st' + i + 'En'); if (en) en.checked = true;
          profInit('st' + i + 'Prof', '');
          stShow(i, true);
          stSyncHead(i);
          stSyncAction(i);
          var name = document.getElementById('st' + i + 'Name');
          if (name && name.focus) name.focus();
          return;
        }
      }
    }
    function stRemove(i) {
      if (!confirm('删除任务 ' + (i + 1) + '？点击“保存自定义任务”后生效。')) return;
      stDirty = true; stRevision++;
      ['Name', 'Tgt', 'Pay', 'Prof', 'ProfCustom', 'Time', 'Sender', 'Body'].forEach(function(sfx){ var el = document.getElementById('st' + i + sfx); if (el) el.value = ''; });
      var el = document.getElementById('st' + i + 'Days'); if (el) el.value = 30;
      el = document.getElementById('st' + i + 'Act'); if (el) el.value = 0;
      el = document.getElementById('st' + i + 'En'); if (el) el.checked = false;
      el = document.getElementById('st' + i + 'Back'); if (el) el.checked = true;
      el = document.getElementById('st' + i + 'ProfSel'); if (el) el.value = '';
      el = document.getElementById('st' + i + 'ProfCustom'); if (el) el.style.display = 'none';
      ['Sys', 'Reply'].forEach(function(sfx) { var box = document.getElementById('st' + i + sfx); if (box) box.checked = false; });
      stSetVal('st' + i + 'Timeout', 300);
      stShow(i, false);
    }
    function stSyncHead(i) {
      var name = document.getElementById('st' + i + 'Name');
      var sum = document.getElementById('st' + i + 'Sum');
      if (sum) sum.textContent = name && name.value ? name.value : '';
      var en = document.getElementById('st' + i + 'En');
      applyCardEnabled(document.getElementById('stTask' + i), !!(en && en.checked));
    }
    function stArmForm() {
      // stForm 标志只在状态成功回填后注入：加载失败/未完成时点保存
      // 不会带上 stForm，固件就不会用一屏默认值清掉已保存的任务
      if (document.getElementById('stFormFlag')) return;
      var form = document.getElementById('stForm');
      if (!form) return;
      var flag = document.createElement('input');
      flag.type = 'hidden'; flag.name = 'stForm'; flag.value = '1'; flag.id = 'stFormFlag';
      form.appendChild(flag);
    }
    function stSetVal(id, v) { var el = document.getElementById(id); if (el) el.value = (v == null ? '' : v); }
    function stCardUsed(t) { return !!(t.enabled || t.name || t.profile || t.target || t.payload); }
    function stLoadStatus(polling) {
      stBuildCards();
      var form = document.getElementById('stForm');
      var fillForm = !polling && !document.getElementById('stFormFlag');
      fetch('/schedtask?action=status&_=' + Date.now(), {cache:'no-store'}).then(jsonOrThrow).then(function(d) {
        if (!panelActive('keepalive') || form !== document.getElementById('stForm')) return;
        var tasks = Array.isArray(d.tasks) ? d.tasks : [];
        for (var i = 0; i < tasks.length && i < ST_MAX; i++) {
          var t = tasks[i];
          if (fillForm && !document.getElementById('stFormFlag')) {  // 仅首次成功加载回填，后续状态查询保留编辑
            var el = document.getElementById('st' + i + 'En'); if (el) el.checked = !!t.enabled;
            el = document.getElementById('st' + i + 'Back'); if (el) el.checked = !!t.switchBack;
            stSetVal('st' + i + 'Name', t.name); stSetVal('st' + i + 'Days', t.intervalDays);
            stSetVal('st' + i + 'Act', t.action);
            var minute = Number(t.startMinute == null ? -1 : t.startMinute);
            stSetVal('st' + i + 'Time', minute < 0 ? '' : ('0' + Math.floor(minute / 60)).slice(-2) + ':' + ('0' + (minute % 60)).slice(-2));
            el = document.getElementById('st' + i + 'Sys'); if (el) el.checked = !!t.checkSystem;
            el = document.getElementById('st' + i + 'Reply'); if (el) el.checked = !!t.checkReply;
            stSetVal('st' + i + 'Sender', t.replySender); stSetVal('st' + i + 'Body', t.replyBody);
            stSetVal('st' + i + 'Timeout', t.replyTimeoutSec == null ? 300 : t.replyTimeoutSec);
            stSyncAction(i);
            stSetVal('st' + i + 'Tgt', t.target); stSetVal('st' + i + 'Pay', t.payload);
            profInit('st' + i + 'Prof', t.profile || '');
            stShow(i, stCardUsed(t));
            stSyncHead(i);
          }
          var cd = document.getElementById('st' + i + 'Countdown');
          if (cd) {
            if (!t.enabled) cd.textContent = '未启用';
            else if (!d.timeValid) cd.textContent = '时间未同步';
            else if (t.daysLeft < 0) cd.textContent = '待建立基准日';
            else if (t.daysLeft === 0) cd.textContent = '已到期，等待执行';
            else cd.textContent = t.nextLocal ? ('下次 ' + t.nextLocal) : ('约 ' + t.daysLeft + ' 天后');
          }
        }
        if (!polling) {
          stShow(0, document.getElementById('stTask0').style.display !== 'none');
          stArmForm();
          var add = document.getElementById('stAddBtn'); if (add) add.disabled = false;
        }
        if (d.jobQueued || d.jobRunning) {
          showToast(d.jobMessage || '定时任务后台执行中…', 'loading');
        } else if (d.jobDone && polling) {
          showToast(d.jobMessage || (d.jobSuccess ? '定时任务已完成' : '定时任务失败'), d.jobSuccess ? 'ok' : 'err');
        }
        if (stTimer) clearTimeout(stTimer);
        if (d.jobQueued || d.jobRunning) stTimer = setTimeout(function(){ stLoadStatus(true); }, 2000);
      }).catch(function(e){
        if (!panelActive('keepalive')) return;
        if (polling) showToast('任务状态查询失败: ' + e, 'err');
      });
    }
    function saveScopedForm(formId, flagId) {
      if (flagId && !document.getElementById(flagId)) return Promise.resolve(false);
      var f = document.getElementById(formId);
      if (!f) return Promise.resolve(false);
      var fd = new FormData(f);
      var body = new URLSearchParams();
      fd.forEach(function(v, k){ body.append(k, v); });
      body.append('ajax', '1');
      return fetchSaveWithTimeout(body).then(function(r) {
        if (!r.ok) return false;
        return ensureConfig(true).catch(function(){ return null; }).then(function(){ return true; });
      });
    }
    // 立即执行前只保存对应任务域：避免一个按钮顺手重写其它定时配置
    function kaSaveForm() { return saveScopedForm('kaForm', 'kaFormFlag'); }
    function stSaveForm() { return saveScopedForm('stForm', 'stFormFlag'); }
    function stRun(i) {
      if (!confirm('立即执行任务 ' + (i + 1) + '？将先保存当前配置再执行。')) return;
      showToast('正在保存并提交任务…', 'loading');
      stSaveForm().then(function(saved) {
        if (!saved) { showToast('保存失败，未执行', 'err'); return; }
        csrfFetch('/schedtask?action=run&index=' + i, {method:'POST', cache:'no-store'}).then(jsonOrThrow).then(function(d) {
          if (d.success) { showToast(d.message || '任务已排队', 'loading'); stLoadStatus(true); }
          else { showToast(d.message || '任务启动失败', 'err'); }
        }).catch(function(e){ showToast('请求失败: ' + e, 'err'); });
      }).catch(function(e){ showToast('保存失败: ' + e, 'err'); });
    }
    function stResetBase(i) {
      if (!confirm('把任务 ' + (i + 1) + ' 的基准日重置为今天？')) return;
      csrfFetch('/schedtask?action=reset&index=' + i, {method:'POST', cache:'no-store'}).then(jsonOrThrow).then(function(d) {
        showToast(d.message || (d.success ? '基准日已重置' : '重置失败'), d.success ? 'ok' : 'err');
        stLoadStatus(true);
      }).catch(function(e){ showToast('请求失败: ' + e, 'err'); });
    }

    // ---- NET 指示灯临时开关 ----
    function netLedTemp(on) {
      showToast((on ? '正在开启' : '正在关闭') + ' NET 指示灯…', 'loading');
      csrfFetch('/netled?action=' + (on ? 'on' : 'off'), {method:'POST', cache:'no-store'}).then(jsonOrThrow).then(function(d) {
        showToast(d.message || (d.success ? (on ? 'NET 灯已开启' : 'NET 灯已关闭') : '操作失败'), d.success ? 'ok' : 'err');
      }).catch(function(e){ showToast('请求失败: ' + e, 'err'); });
    }

    // ---- Overview dashboard (live /status) ----
    function ovSet(id, v) { var e = document.getElementById(id); if (e) e.textContent = v; }
    function fmtCsq(c) {
      if (c == null || c >= 99 || c < 0) return '无信号';
      var dbm = -113 + 2 * c;
      return dbm + ' dBm';
    }
    function modemPhaseText(d) {
      var p = d && d.modemInitPhase;
      if (p === 'powering') return '模组上电中';
      if (p === 'at_ready') return 'AT已就绪';
      if (p === 'registering') return '网络注册中';
      if (p === 'sim_locked') return 'SIM 已锁定';
      if (p === 'sampling') return '读取信息中';
      if (p === 'ready') return '已就绪';
      if (p === 'failed') return '注册超时';
      return d && d.modemReady ? '已就绪' : '启动中';
    }
    function signalPendingText(d) {
      if (!d || !d.signalFresh) {
        if (d && d.modemInitPhase === 'sampling') return modemPhaseText(d);
        if (Date.now() < modemSampleUntil) return '采样中';
        return d && d.modemReady ? '未刷新' : modemPhaseText(d);
      }
      if (!d.modemReady && d.modemInitPhase !== 'ready') return '注册中';
      return '无信号';
    }
    function fmtCsqStatus(d) {
      return (!d || d.csq == null || d.csq >= 99 || d.csq < 0) ? signalPendingText(d) : (d.csq + ' /31');
    }
    function fmtRssiStatus(d) {
      return (!d || d.csq == null || d.csq >= 99 || d.csq < 0) ? signalPendingText(d) : fmtCsq(d.csq);
    }
    function pendingValue(v, fresh, d) {
      return v || ((d && d.modemInitPhase === 'sampling') ? '读取中' : (fresh ? '--' : (Date.now() < modemSampleUntil ? '采样中' : '未刷新')));
    }
    function apnText(d) {
      if (d.apnSim) return d.apnSim;
      if (d.apn) return d.apn;
      if (d && d.modemInitPhase === 'sampling') return '读取中';
      if (Date.now() < modemSampleUntil && !d.identityFresh) return '采样中';
      if (!d.identityFresh && d.modemReady) return '未刷新';
      return '自动（运营商默认）';
    }
    var devTz = 480;  // 设备时区分钟偏移(从 /status 更新)，按此格式化时间，与查看者所在时区无关
    var apHandled = false;  // 配网模式只自动跳转一次
    function fmtEpoch(ep) {
      if (!ep) return '(无)';
      return new Date((ep + devTz * 60) * 1000).toISOString().slice(0, 16).replace('T', ' ');
    }
    // 详情抽屉里用到秒的完整时间
    function fmtEpochFull(ep) {
      if (!ep) return '(无)';
      return new Date((ep + devTz * 60) * 1000).toISOString().slice(0, 19).replace('T', ' ');
    }
    function fmtClockEpoch(ep) {
      if (!ep) return '--';
      return new Date((ep + devTz * 60) * 1000).toISOString().slice(11, 19);
    }
    function fmtRsrp(r) { if (r == null || r >= 0 || r < -200) return '--'; return r + ' dBm'; }
    function fmtDb(v, unit) { if (v == null || v === 999 || v < -200) return '--'; return v + (unit || ' dB'); }
    function fmtUptime(s) { var h = Math.floor(s / 3600), m = Math.floor((s % 3600) / 60), x = s % 60; return h + ':' + ('0' + m).slice(-2) + ':' + ('0' + x).slice(-2); }
    // ESP-IDF esp_reset_reason_t 显示名；11=USB 外设复位，常见于 USB 串口/下载/主机重新枚举。
    function resetReasonText(v) {
      var m = {0:'未知',1:'上电/复位键',2:'外部引脚',3:'软件重启',4:'异常崩溃',5:'中断看门狗',6:'任务看门狗',7:'其他看门狗',8:'深睡眠唤醒',9:'棕断/欠压',10:'SDIO复位',11:'USB复位',12:'JTAG复位',13:'eFuse错误',14:'电源毛刺',15:'CPU锁死'};
      return (m[v] || '原因码') + ' (' + v + ')';
    }
    function kb(b) { return Math.round(b / 1024) + ' KB'; }
    // 信号量表填充：raw 映射到 lo..hi 百分比，按 warnAt/okAt 染色(越大越好)
    function setGauge(id, raw, lo, hi, label, warnAt, okAt) {
      var fill = document.getElementById(id), vEl = document.getElementById(id + 'V');
      if (vEl) vEl.textContent = label;
      if (!fill) return;
      var bad = (raw == null || raw === 999 || raw < -200 || (lo === 0 && hi === 31 && raw >= 99));
      if (bad) { fill.style.width = '0'; fill.className = 'fill'; return; }
      var pct = Math.max(2, Math.min(100, (raw - lo) / (hi - lo) * 100));
      fill.style.width = pct + '%';
      fill.className = 'fill ' + (raw >= okAt ? 'ok' : raw >= warnAt ? 'warn' : 'bad');
    }
    var statusTimer = null, statusPolling = false, statusSeq = 0, statusAbort = null, statusLoading = false, statusFailCount = 0, devEpochBase = 0, devEpochBaseMs = 0, latestStatusKey = '', statusFastUntil = 0, modemSampleUntil = 0;
    var modemSampleAwaitingResponse = false;
    var modemNotifyRequested = false, modemNoticeKey = '';
    function modemSampleRequestFailed() {
      modemSampleAwaitingResponse = false;
      var btn = document.getElementById('modemRefreshButton');
      if (btn) { btn.disabled = false; btn.textContent = '重试刷新'; }
      ovSet('modemSampleResult', '刷新请求未确认，请重试或等待状态恢复');
      if (modemNotifyRequested) showToast('刷新请求未确认，请重试或等待状态恢复', 'err');
      modemNotifyRequested = false; modemNoticeKey = '';
    }
    function renderModemSampleState(d) {
      if (modemSampleAwaitingResponse) return;
      var requested = Number(d.modemSampleRequested || 0);
      var pending = requested !== Number(d.modemSampleCompleted || 0);
      var running = !!d.modemSampleRunning;
      var btn = document.getElementById('modemRefreshButton');
      if (btn) {
        btn.disabled = pending || running;
        btn.textContent = running ? '采样中...' : (pending ? '等待 AT 通道...' : '刷新模组信息');
      }
      var message = '';
      if (pending || running) {
        message = running ? '正在读取模组信息' : '刷新已排队，等待 AT 通道就绪且空闲';
        modemSampleUntil = Date.now() + 15000;
        statusFastUntil = Date.now() + 15000;
      } else if (requested) {
        modemSampleUntil = 0;
        var missing = [];
        if (!d.iccid) missing.push('ICCID');
        if (!d.operator) missing.push('运营商');
        message = missing.length ? '采样已完成，' + missing.join('、') + '仍未读到；请查看日志中的查询结果，后台会继续重试' : '模组信息刷新完成';
      }
      ovSet('modemSampleResult', message);
      var notice = document.getElementById('modemSampleResult'); if (notice) notice.hidden = true;
      if (modemNotifyRequested && message && modemNoticeKey !== message) {
        modemNoticeKey = message;
        showToast(message, pending || running ? 'loading' : 'ok');
        if (!pending && !running) modemNotifyRequested = false;
      }
    }
    function deviceEpochNow() {
      if (!devEpochBase) return 0;
      return devEpochBase + Math.floor((Date.now() - devEpochBaseMs) / 1000);
    }
    function updateDeviceClockLabel() {
      var ep = deviceEpochNow();
      if (ep) ovSet('ovRefresh', '设备 ' + fmtClockEpoch(ep));
    }
    function loadStatus(sample) {
      if (statusLoading) {
        if (sample) setTimeout(function(){ loadStatus(true); }, 300);
        return;  // 上一次 /status 还没回来时不叠加请求，避免 ESP32 被轮询拖慢
      }
      statusLoading = true;
      var seq = ++statusSeq, timedOut = false, finished = false;
      var ctrl = window.AbortController ? new AbortController() : null;
      statusAbort = ctrl;
      var opt = { cache: 'no-store' };
      if (ctrl) opt.signal = ctrl.signal;
      var timeoutId = setTimeout(function() {
        if (finished || seq !== statusSeq) return;
        timedOut = true;
        if (sample) modemSampleRequestFailed();
        if (ctrl) ctrl.abort();
        else {
          // 无 AbortController 时不能真中断：同步放开 statusLoading 闸门，
          // 否则一个挂死的 /status 会永久冻结概览刷新
          ovSet('ovRefresh', '刷新超时');
          finished = true;
          statusLoading = false;
        }
      }, 7000);
      var url = '/status?' + (sample ? 'sample=1&' : '') + '_=' + Date.now();
      fetch(url, opt).then(jsonOrThrow).then(function(d) {
        if (seq !== statusSeq || timedOut) return;  // 旧响应直接丢弃，只显示最新状态
        statusFailCount = 0;
        if (sample) modemSampleAwaitingResponse = false;
        renderModemSampleState(d);
        if (typeof d.tz === 'number') devTz = d.tz;
        if (typeof d.nowEpoch === 'number' && d.nowEpoch > 100000) {
          devEpochBase = d.nowEpoch;
          devEpochBaseMs = Date.now();
          updateDeviceClockLabel();
        }
        // KPI 指标条
        setGauge('gCsq', d.csq, 0, 31, fmtCsqStatus(d), 8, 14);  // CSQ 原始值
        setGauge('gRssi', (d.csq == null || d.csq >= 99) ? null : (-113 + 2 * d.csq), -110, -50, fmtRssiStatus(d), -95, -75);  // RSSI=CSQ 换算 dBm(与诊断"信号查询"一致)
        var samplingNow = Date.now() < modemSampleUntil;
        setGauge('gRsrp', d.rsrp, -120, -70, (samplingNow && (d.rsrp == null || d.rsrp >= 0 || d.rsrp === 999)) ? '采样中' : ((!d.modemReady && (d.rsrp == null || d.rsrp >= 0)) ? '注册后采样' : fmtRsrp(d.rsrp)), -110, -100);
        setGauge('gRsrq', d.rsrq, -20, -3, (samplingNow && (d.rsrq == null || d.rsrq === 999)) ? '采样中' : ((!d.modemReady && (d.rsrq == null || d.rsrq === 999)) ? '注册后采样' : fmtDb(d.rsrq)), -15, -10);
        setGauge('gSinr', d.sinr, 0, 30, (samplingNow && (d.sinr == null || d.sinr === 999)) ? '采样中' : ((!d.modemReady && (d.sinr == null || d.sinr === 999)) ? '注册后采样' : fmtDb(d.sinr)), 0, 13);
        setGauge('gWifi', (d.rssi == null || d.rssi >= 0) ? null : d.rssi, -90, -40, (d.rssi == null || d.rssi >= 0) ? '--' : (d.rssi + ' dBm'), -75, -65);  // WiFi RSSI(质量见下方卡片)
        ovSet('ovData', d.dataEnabled ? '已启用' : '已禁用');
        ovSet('ovDataSub', d.dataEnabled ? (d.cellIp || '获取中') : '零流量');
        ovSet('ovSms', d.smsTotal); ovSet('ovLastSms', '最近 ' + fmtEpoch(d.lastSmsEpoch));
        ovSet('ovInbox', d.inboxCount + ' 条');
        var busyQueues = !!(d.slowBusy || d.fwdQueueDepth || d.queueDepth || d.outSmsQueueDepth || d.emailQueueDepth);
        if (busyQueues) statusFastUntil = Date.now() + 12000;
        var lk = [d.smsTotal, d.lastSmsEpoch, d.inboxCount, d.fwdQueueDepth, d.queueDepth, d.slowBusy ? 1 : 0].join(':');
        if (lk !== latestStatusKey) {
          latestStatusKey = lk;
          loadLatestOtp();
        }
        // 设备 / 固件信息卡片
        ovSet('dvHeap', kb(d.freeHeap) + ' · 最低 ' + kb(d.minFreeHeap));
        window.__upt = d.uptime; ovSet('dvUptime', fmtUptime(d.uptime)); ovSet('dvEspVer', d.version);
        ovSet('dvTemp', (d.chipTemp != null ? d.chipTemp + ' ℃' : '--'));
        if (d.chipModel) ovSet('dvTempLabel', '芯片温度（' + d.chipModel + ' 片内）');
        ovSet('dvMfr', pendingValue(d.mfr, d.identityFresh, d)); ovSet('dvModel', pendingValue(d.model, d.identityFresh, d)); ovSet('dvFw', pendingValue(d.fwver, d.identityFresh, d));
        // SIM 卡信息
        ovSet('tOp', d.operator || (d.modemInitPhase === 'sampling' ? '读取中' : (d.identityFresh ? '未读到' : (d.modemReady ? '未刷新' : modemPhaseText(d))))); ovSet('tModem', modemPhaseText(d));
        ovSet('tCellIp', d.dataEnabled ? (d.cellIp || '获取中') : '— (未启用)');
        ovSet('tPhone', d.phone || '--'); ovSet('tImei', pendingValue(d.imei, d.identityFresh, d)); ovSet('tIccid', pendingValue(d.iccid, d.identityFresh, d));
        ovSet('tImsi', pendingValue(d.imsi, d.identityFresh, d)); ovSet('tApn', apnText(d));
        var simLock = document.getElementById('simLockStatus');
        if (simLock) {
          var lockNames = {ready:'SIM 已就绪', pin:'SIM 正在等待 PIN', puk:'SIM 正在等待 PUK', absent:'未检测到 SIM', other:'SIM 处于不支持的锁定状态', unknown:'SIM 状态未知'};
          simLock.textContent = (lockNames[d.simState] || d.simState || 'SIM 状态未知') +
            (d.simCredentialMatched ? '；已匹配 ICCID 凭据' : '') +
            (d.simUnlockMessage ? '；' + d.simUnlockMessage : '');
          simLock.className = 'result-box ' + (d.simState === 'ready' ? 'result-success' : (d.simState === 'pin' || d.simState === 'puk' ? 'result-error' : 'result-info'));
        }
        renderNetworkConnection(d);
        var ssidIn = document.getElementById('wifiSsidIn');
        if (ssidIn && d.ssid && !d.apMode && !ssidIn.value) ssidIn.value = d.ssid;
        // WiFi 详细信息卡片(独立卡，原"网络与SIM"里的 WiFi 行已移出)
        ovSet('wfSsid', d.ssid || '--');
        ovSet('wfIp', d.ip || '--'); ovSet('wfGw', d.gw || '--'); ovSet('wfMask', d.mask || '--');
        ovSet('wfDns', d.dns || '--'); ovSet('wfMac', d.mac || '--'); ovSet('wfBssid', d.bssid || '--');
        ovSet('wfChan', (d.chan != null && d.chan > 0) ? d.chan : '--');
        // 转发与系统
        var qText = d.fwdQueueDepth + ' / ' + d.queueDepth + ' / ' + (d.outSmsQueueDepth || 0) + ' / ' + (d.emailQueueDepth || 0);
        if (d.slowBusy) qText += ' · 推送中';
        ovSet('tQueue', qText);
        ovSet('tMaxBlock', kb(d.maxAllocHeap));
        ovSet('tReset', resetReasonText(d.resetReason));
        ovSet('tTime', (d.timeSynced ? '已同步 ' : '未同步 ') + (d.nowEpoch > 100000 ? fmtEpoch(d.nowEpoch) : '--'));
        ovSet('cfgEmail', d.emailEnabled ? (d.emailConfigured ? '已配置' : '未配置') : '已关闭');
        ovSet('cfgPush', d.pushEnabled ? ((d.pushEnabledCount || 0) + ' 个已启用') : '已关闭');
        ovSet('cfgAdmin', d.adminPhone || '--');
        if (d.apMode && !apHandled) {
          apHandled = true;
          switchPanel('sim');  // WiFi 配网表单在 SIM/网络页
        }
      }).catch(function() {
        if (seq !== statusSeq) return;
        statusFailCount++;
        if (sample) modemSampleRequestFailed();
        if (timedOut) { ovSet('ovRefresh', '刷新超时'); return; }
        ovSet('ovRefresh', '刷新失败');
      }).then(function() {
        if (seq !== statusSeq) return;
        finished = true;
        statusLoading = false;
        clearTimeout(timeoutId);
        if (statusAbort === ctrl) statusAbort = null;
      });
    }
    function scheduleStatusPoll(delay) {
      if (!statusPolling || statusTimer) return;
      statusTimer = setTimeout(function() {
        statusTimer = null;
        if (!statusPolling) return;
        if (!document.hidden) loadStatus();
        scheduleStatusPoll(Date.now() < statusFastUntil ? 800 : 2000);
      }, delay);
    }
    function startStatusPoll() {
      if (statusPolling) return;
      statusPolling = true;
      scheduleStatusPoll(500);
      // 运行时长本地秒表：每秒自增显示(不靠轮询)，由 loadStatus 拉到的 uptime 校准
      if (!window.__uptTimer) window.__uptTimer = setInterval(function(){
        if (window.__upt != null && !document.hidden) { window.__upt++; var e = document.getElementById('dvUptime'); if (e) e.textContent = fmtUptime(window.__upt); }
        if (!document.hidden) updateDeviceClockLabel();
      }, 1000);
    }
    function stopStatusPoll() { statusPolling = false; if (statusTimer) { clearTimeout(statusTimer); statusTimer = null; } }
    function refreshModemInfo(btn) {
      modemSampleAwaitingResponse = true;
      modemNotifyRequested = true; modemNoticeKey = '';
      if (btn) { btn.disabled = true; btn.textContent = '提交刷新...'; }
      ovSet('modemSampleResult', '正在提交刷新请求');
      var notice = document.getElementById('modemSampleResult'); if (notice) notice.hidden = true;
      showToast('正在提交模组信息刷新请求', 'loading');
      modemSampleUntil = Date.now() + 15000;
      statusFastUntil = Date.now() + 15000;
      loadStatus(true);
      [700, 1500, 2500, 4000].forEach(function(delay) {
        setTimeout(function() { if (panelActive('overview')) loadStatus(); }, delay);
      });
    }

    // ---- SIM / 网络 ----
    // ---- SMS (收 / 发) ----
    var smsBox = 'recv';
    function smsTab(b) {
      smsBox = b;
      syncSmsTabs();
      loadMessages();
    }
    function inboxStatusInfo(m) {
      var st = (m && m.status) || (m && m.fwd ? 'forwarded' : 'pending');
      if (st === 'forwarded') return { text: '已转发', cls: ' ok' };
      if (st === 'dropped') return { text: '已丢弃', cls: '' };
      if (st === 'failed') return { text: '转发失败', cls: ' bad' };
      return { text: '待处理', cls: ' wait' };
    }
    // 验证码提取：返回 { code, index }，用于精确切片高亮，避免误高亮正文前置的订单号或日期片段
    function otpExtractMatch(t) {
      t = String(t);
      var kw = t.search(/[验驗][证證][码碼]|[校检檢][验驗][码碼]|[动動][态態]密?[码碼]|[确確][认認][码碼]|激活[码碼]|安全[码碼]|取件[码碼]|[授][权權][码碼]|[随隨][机機][码碼]|短信[码碼]|登[录錄入][码碼]|一次性|verif|one[- ]?time|otp|passcode|auth code|security code|\b2fa\b|\bcode\b|\bpin\b/i);
      if (kw < 0) return null;
      var re = /\d{4,8}/g, m, first = null, after = null;
      while ((m = re.exec(t))) {
        var s = m[0], i = m.index, j = i + s.length;
        var prev = i > 0 ? t.charAt(i - 1) : '', next = j < t.length ? t.charAt(j) : '';
        if (/\d/.test(prev) || /\d/.test(next)) continue;                    // 更长数字串的一段
        if (/[\/:.\-]/.test(prev) && /\d/.test(t.charAt(i - 2) || '')) continue;  // 日期/时间后半段
        if (/[\/:.\-]/.test(next) && /\d/.test(t.charAt(j + 1) || '')) continue;  // 日期/时间前半段
        if (!first) first = { code: s, index: i };
        if (i > kw) { after = { code: s, index: i }; break; }
      }
      return after || first;
    }
    function otpExtract(t) {
      var hit = otpExtractMatch(t);
      return hit ? hit.code : '';
    }
    function formatSmsBodyHtml(text, otpHit) {
      var raw = String(text || '');
      if (!otpHit || !otpHit.code || otpHit.index < 0) return htmlEsc(raw);
      return htmlEsc(raw.slice(0, otpHit.index)) +
        '<mark>' + htmlEsc(otpHit.code) + '</mark>' +
        htmlEsc(raw.slice(otpHit.index + otpHit.code.length));
    }
    function htmlEsc(s) { return String(s).replace(/[&<>"]/g, function(c){ return {'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]; }); }
    function copyText(txt) {
      if (!navigator.clipboard) { showToast('当前浏览器不支持复制，请手动复制', 'err'); return; }
      navigator.clipboard.writeText(txt).then(function(){ showToast('已复制', 'ok'); })
        .catch(function(){ showToast('复制失败，请手动复制', 'err'); });
    }
    function loadMessages() {
      var box = document.getElementById('inboxList');
      if (!box) return;
      var reqBox = smsBox;
      var seq = ++messageSeq;
      if (messageAbort) messageAbort.abort();
      var ctrl = window.AbortController ? new AbortController() : null;
      messageAbort = ctrl;
      var sent = (smsBox === 'sent');
      // 有同类缓存先即时渲染(避免每次进入都空白"加载中")，再后台拉取刷新
      if (window.__msgFull && window.__msgBox === (sent ? 'sent' : 'recv')) renderMessages();
      else box.textContent = '加载中...';
      var opt = {cache:'no-store'};
      if (ctrl) opt.signal = ctrl.signal;
      fetch('/messages' + (sent ? '?box=sent&' : '?') + '_=' + Date.now(), opt).then(jsonOrThrow).then(function(arr) {
        if (seq !== messageSeq || !panelActive('inbox') || reqBox !== smsBox) return;
        if (!Array.isArray(arr)) arr = [];
        window.__msgFull = arr;                 // 全量缓存：搜索本地过滤，不再每按键请求
        window.__msgBox = sent ? 'sent' : 'recv';
        var cnt = document.getElementById(sent ? 'cntSent' : 'cntRecv');
        if (cnt) cnt.textContent = arr.length ? String(arr.length) : '';
        renderMessages();
      }).catch(function(e) {
        if (seq !== messageSeq || !panelActive('inbox') || (e && e.name === 'AbortError')) return;
        if (document.getElementById('inboxList') === box) { box.textContent = ''; showToast('无法获取短信', 'err'); }
      }).then(function(){ if (messageAbort === ctrl) messageAbort = null; });
    }
    // 仅用缓存过滤+渲染(搜索框输入调用，零网络请求，瞬时响应)
    function renderMessages() {
      var box = document.getElementById('inboxList');
      if (!box) return;
      var sent = (window.__msgBox === 'sent');
      var qEl = document.getElementById('smsSearch');
      var q = (qEl && qEl.value || '').trim().toLowerCase();
      var arr = window.__msgFull || [];
      if (q) arr = arr.filter(function(m){ var who = sent ? (m.target||'') : (m.sender||''); return (who + ' ' + (m.text||'')).toLowerCase().indexOf(q) >= 0; });
      box.innerHTML = '';
      window.__msgCache = arr;
      if (!arr.length) {
        var em = document.createElement('div'); em.className = 'msg-empty';
        em.textContent = q ? ('未匹配 “' + q + '”') : (sent ? '(暂无已发送短信)' : '(暂无短信)'); box.appendChild(em); return;
      }
      var fragment = document.createDocumentFragment();
      arr.forEach(function(m) {
          var d = document.createElement('div'); d.className = 'msg'; d.style.cursor = 'pointer'; d.onclick = function(){ openMsgDrawer(m.id); };
          var h = document.createElement('div'); h.className = 'msg-head';
          var s = document.createElement('span'); s.className = 'msg-sender';
          var right = document.createElement('span'); right.style.display = 'flex'; right.style.gap = '6px'; right.style.alignItems = 'center';
          var otpHit = sent ? null : otpExtractMatch(m.text || '');
          var otp = otpHit ? otpHit.code : '';
          if (otp) {
            var oc = document.createElement('span'); oc.className = 'msg-chip otp'; oc.textContent = otp; oc.title = '点击复制验证码';
            oc.onclick = function(ev){ ev.stopPropagation(); copyText(otp); };
            right.appendChild(oc);
          }
          var chip = document.createElement('span'); chip.className = 'msg-chip';
          if (sent) {
            s.textContent = m.target || '(未知)';
            chip.textContent = m.ok ? '发送成功' : '发送失败'; chip.className += m.ok ? ' ok' : ' bad';
          } else {
            s.textContent = m.sender || '(未知)';
            var st = inboxStatusInfo(m);
            chip.textContent = st.text; chip.className += st.cls;
          }
          right.appendChild(chip);
          h.appendChild(s); h.appendChild(right);
          var t = document.createElement('div'); t.className = 'msg-time';
          t.textContent = fmtEpoch(sent ? m.sent : m.recv);
          // 列表里长正文折叠到 4 行(点开抽屉看全文)，避免一条长短信占满整屏
          var b = document.createElement('div'); b.className = 'msg-body clamp';
          b.innerHTML = formatSmsBodyHtml(m.text || '', otpHit);
          d.appendChild(h); d.appendChild(t); d.appendChild(b); fragment.appendChild(d);
        });
      box.appendChild(fragment);
    }

    // ---- System maintenance ----
    function sysReboot() {
      if (!confirm('确定重启设备？约 15 秒后恢复。')) return;
      var r = document.getElementById('sysResult');
      setResult(r, 'result-box result-loading', '正在重启...');
      csrfFetch('/reboot', {method:'POST', cache:'no-store'}).then(jsonOrThrow).then(function(d){
        setResult(r, 'result-box result-success', d.message);
      }).catch(function(){ setResult(r, 'result-box result-info', '设备正在重启，请稍后刷新页面'); });
    }
    function sysFactory() {
      if (!confirm('确定恢复出厂设置？将清空所有配置并重启，不可撤销！')) return;
      if (!confirm('再次确认：账号/邮件/推送/保号等全部配置都会被清除！')) return;
      var r = document.getElementById('sysResult');
      setResult(r, 'result-box result-loading', '正在清除配置并重启...');
      csrfFetch('/factory', {method:'POST', cache:'no-store'}).then(jsonOrThrow).then(function(d){
        setResult(r, 'result-box result-success', d.message);
      }).catch(function(){ setResult(r, 'result-box result-info', '设备正在重启，请稍后用默认账号登录'); });
    }

    // ---- eSIM 本地管理 ----
    function simPukUnlock() {
      if (!confirm('PUK 输错可能永久锁死 SIM。确认使用当前 ICCID 已保存的 PUK，并把已保存 PIN 设置为新 PIN？')) return;
      csrfFetch('/modem?action=sim-puk', {method:'POST', cache:'no-store'}).then(jsonOrThrow).then(function(d){
        showToast(d.message || 'PUK 解锁请求已提交', d.success ? 'ok' : 'err');
        loadStatus();
      }).catch(function(e){ showToast('PUK 解锁请求失败: ' + e, 'err'); });
    }
    var esimTimer = null;
    function esimStateText(s) {
      if (s === 'enabled') return '启用';
      if (s === 'disabled') return '禁用';
      return s || '未知';
    }
    function esimMaskedId(id) {
      id = String(id || '');
      return id.length > 8 ? id.slice(0, 4) + '****' + id.slice(-4) : id;
    }
    function esimActionButton(label, cls, action, id, nick) {
      var btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'btn btn-sm ' + cls;
      btn.textContent = label;
      btn.onclick = function(){ esimRun(action, id, nick); };
      return btn;
    }
    function esimRenderInstall(d) {
      var host = document.getElementById('esimInstallHost');
      var matching = document.getElementById('esimInstallMatchingId');
      var status = document.getElementById('esimInstallStatus');
      var start = document.getElementById('esimInstallStartBtn');
      var confirmationBox = document.getElementById('esimConfirmationBox');
      var confirmationInput = document.getElementById('esimConfirmationCode');
      var confirmationSubmit = document.getElementById('esimConfirmationSubmitBtn');
      if (!host || !matching || !start) return;
      if (status) status.hidden = true;  // 下载过程由统一 toast 反馈，卡片保留安装信息与确认码输入。
      var busy = !!(d.jobQueued || d.jobRunning);
      var active = busy && d.action === 'install-start';
      var waitingConfirmation = active && d.installPhase === 'waiting_confirmation';
      start.disabled = busy;
      host.textContent = (!busy && d.action !== 'install-start') ? '--' : (d.installHost || '--');
      matching.textContent = (!busy && d.action !== 'install-start') ? '--' : (d.installMatchingIdMasked || '--');
      if (confirmationBox && confirmationInput && confirmationSubmit) {
        confirmationBox.style.display = waitingConfirmation ? '' : 'none';
        if (!waitingConfirmation) confirmationInput.value = '';
        confirmationSubmit.disabled = !waitingConfirmation || !confirmationInput.value.trim();
        confirmationInput.oninput = function() {
          confirmationSubmit.disabled = !this.value.trim();
        };
      }
    }
    function esimRender(d) {
      esimRenderInstall(d);
      var el = document.getElementById('esimEid'); if (el) el.textContent = d.eid || '未读取';
      el = document.getElementById('esimCount'); if (el) el.textContent = '共 ' + String(d.profileCount == null ? 0 : d.profileCount) + ' 个';
      el = document.getElementById('esimUpdated'); if (el) el.textContent = d.updatedLocal || '--';
      var tbody = document.getElementById('esimProfiles');
      if (!tbody) return;
      tbody.innerHTML = '';
      var profiles = Array.isArray(d.profiles) ? d.profiles : [];
      esimOptions = profileOptionsFromProfiles(profiles);
      if (!profiles.length) {
        var empty = document.createElement('tr');
        var cell = document.createElement('td');
        cell.colSpan = 4;
        cell.className = 'msg-empty';
        cell.textContent = '尚未读取 eSIM Profile';
        empty.appendChild(cell);
        tbody.appendChild(empty);
        return;
      }
      profiles.forEach(function(p) {
        var id = p.iccid || p.isdpAid || '';
        var row = document.createElement('tr');
        var iccid = document.createElement('td');
        iccid.textContent = p.iccid || p.isdpAid || '--';
        var nick = document.createElement('td');
        nick.className = 'nick';
        nick.textContent = p.nickname || p.profileName || p.serviceProvider || '--';
        var state = document.createElement('td');
        state.className = p.state === 'enabled' ? 'state-enabled' : 'state-disabled';
        state.textContent = esimStateText(p.state);
        var ops = document.createElement('td');
        var wrap = document.createElement('div');
        wrap.className = 'ops';
        if (p.state === 'enabled') {
          wrap.appendChild(esimActionButton('禁用', 'btn-danger', 'disable', id, p.nickname || ''));
          wrap.appendChild(esimActionButton('昵称', 'btn-secondary', 'nickname', id, p.nickname || ''));
        } else {
          wrap.appendChild(esimActionButton('切换/启用', 'btn-secondary', 'switch', id, p.nickname || ''));
          wrap.appendChild(esimActionButton('昵称', 'btn-secondary', 'nickname', id, p.nickname || ''));
          wrap.appendChild(esimActionButton('删除', 'btn-danger', 'delete', id, p.nickname || ''));
        }
        ops.appendChild(wrap);
        row.appendChild(iccid); row.appendChild(nick); row.appendChild(state); row.appendChild(ops);
        tbody.appendChild(row);
      });
      if (d.jobQueued || d.jobRunning) {  // 任务执行中禁用操作按钮，避免误触重复提交
        var btns = tbody.getElementsByTagName('button');
        for (var bi = 0; bi < btns.length; bi++) btns[bi].disabled = true;
      }
    }
    function esimLoadStatus(polling) {
      fetch('/esim?action=status&_=' + Date.now(), {cache:'no-store'}).then(jsonOrThrow).then(function(d) {
        if (!panelActive('sim')) return;
        d = d || {};
        esimRender(d);
        // 仅在主动跟踪任务(polling)时弹 toast，被动打开面板不因历史已完成任务误弹旧消息
        if (polling) {
          if (d.jobQueued || d.jobRunning) {
            showToast(d.jobMessage || 'eSIM 操作后台执行中…', 'loading');
          } else if (d.jobDone) {
            showToast(d.message || (d.jobSuccess ? 'eSIM 操作已完成' : 'eSIM 操作失败'), d.jobSuccess ? 'ok' : 'err');
          }
        }
        if (esimTimer) clearTimeout(esimTimer);
        if (d.jobQueued || d.jobRunning) esimTimer = setTimeout(function(){ esimLoadStatus(true); }, 1500);
      }).catch(function(e) {
        if (!panelActive('sim')) return;
        if (polling) showToast('eSIM 状态查询失败: ' + e, 'err');
      });
    }
    function esimStart(action, body) {
      showToast('正在提交 eSIM 任务…', 'loading');
      csrfFetch('/esim?action=' + encodeURIComponent(action), {method:'POST', cache:'no-store', headers:{'Content-Type':'application/x-www-form-urlencoded'}, body:body || ''}).then(jsonOrThrow).then(function(d) {
        if (d.success && d.queued) { showToast(d.message || 'eSIM 任务已排队', 'loading'); esimLoadStatus(true); }
        else { showToast(d.message || 'eSIM 任务启动失败', 'err'); }
      }).catch(function(e){ showToast('请求失败: ' + e, 'err'); });
    }
    function esimInstallStart() {
      var input = document.getElementById('esimActivationCode');
      var start = document.getElementById('esimInstallStartBtn');
      var compat = document.getElementById('esimEs9CompatMode');
      if (!input || !input.value.trim()) {
        showToast('请输入 Activation Code', 'err');
        return;
      }
      if (start) start.disabled = true;
      showToast('正在提交 eSIM 下载任务…', 'loading');
      csrfFetch('/esim?action=install-start', {
        method: 'POST', cache: 'no-store',
        headers: {'Content-Type': 'application/x-www-form-urlencoded'},
        body: 'activationCode=' + encodeURIComponent(input.value.trim()) +
          (compat && compat.checked ? '&es9CompatMode=1' : '')
      }).then(jsonOrThrow).then(function(d) {
        if (d.success && d.queued) {
          input.value = '';
          showToast(d.message || '下载任务已排队', 'loading');
          esimLoadStatus(true);
        } else {
          if (start) start.disabled = false;
          showToast(d.message || '下载任务启动失败', 'err');
        }
      }).catch(function(e) {
        if (start) start.disabled = false;
        showToast('请求失败: ' + e, 'err');
      });
    }
    function esimInstallSubmitConfirmation() {
      var input = document.getElementById('esimConfirmationCode');
      var submit = document.getElementById('esimConfirmationSubmitBtn');
      if (!input || !input.value.trim()) {
        showToast('请输入 Confirmation Code', 'err');
        return;
      }
      if (submit) submit.disabled = true;
      csrfFetch('/esim?action=install-confirmation-code', {
        method: 'POST', cache: 'no-store',
        headers: {'Content-Type': 'application/x-www-form-urlencoded'},
        body: 'confirmationCode=' + encodeURIComponent(input.value)
      }).then(jsonOrThrow).then(function(d) {
        if (d.success) input.value = '';
        showToast(d.message || 'Confirmation Code 提交失败', d.success ? 'loading' : 'err');
        esimLoadStatus(true);
      }).catch(function(e) {
        if (submit) submit.disabled = false;
        showToast('请求失败: ' + e, 'err');
      });
    }
    function esimInfo() { esimStart('info'); }
    function esimRefresh() { esimStart('refresh'); }
    function esimRun(action, id, nick) {
      id = String(id || '').trim(); nick = String(nick || '').trim();
      if (!id) { showToast('请先选择 Profile', 'err'); return; }
      if (action === 'disable' && !confirm('确定禁用该 eSIM Profile？')) return;
      if (action === 'switch' && !confirm('确定切换/启用该 eSIM Profile？模组可能短暂掉线。')) return;
      if (action === 'delete' && !confirm('确定删除该 eSIM Profile？\n\n' + esimMaskedId(id) + '\n\n删除后需要重新下载安装配置文件。')) return;
      if (action === 'nickname') {
        var nv = prompt('设置该 Profile 昵称（留空清除）', nick);
        if (nv === null) return;  // 用户取消
        esimStart('nickname', 'id=' + encodeURIComponent(id) + '&nickname=' + encodeURIComponent(nv.trim()));
        return;
      }
      var body = 'id=' + encodeURIComponent(id) + '&nickname=' + encodeURIComponent(nick);
      esimStart(action, body);
    }

    // ---- WiFi settings ----
    function renderNetworkConnection(d) {
      var card = document.getElementById('networkCurrent');
      if (!card) return;
      ovSet('networkSsid', d.apMode ? '配网热点已开启' : (d.ssid || '尚未连接 WiFi'));
      ovSet('networkConnection', d.apMode ? '添加 WiFi 网络，让设备接入互联网' : (d.wifiConnected ? '已连接 · ' + (d.ip || '--') + ' · ' + (d.rssi != null ? d.rssi : '--') + ' dBm' : '连接中，请稍候'));
      // 配网模式只自动展开一次，轮询不会打断用户手动收起。
      var details = document.getElementById('wifiConnectDetails');
      if (details && d.apMode && !details.dataset.provisioningShown) {
        details.open = true;
        details.dataset.provisioningShown = '1';
      }
    }
    // 扫描结果统一回填上方配网下拉：无论扫描由“扫描”按钮还是历史列表聚焦触发
    function wifiScanFillSelect(arr) {
      var sel = document.getElementById('wifiScanSel');
      if (!sel) return;
      if (!arr.length) { sel.innerHTML = '<option value="">未发现 WiFi</option>'; return; }
      sel.innerHTML = '<option value="">选择网络（共 ' + arr.length + ' 个）</option>';
      arr.forEach(function(w) {
        var o = document.createElement('option');
        o.value = w.ssid;
        o.textContent = (w.ssid || '(隐藏网络)') + '  ·  ' + w.rssi + ' dBm  ·  ' + (w.enc ? '加密' : '开放');
        sel.appendChild(o);
      });
    }
    function wifiScan() {  // 两张卡的“扫描”按钮共用：强制重扫并同步刷新两处下拉
      var sel = document.getElementById('wifiScanSel');
      if (sel) sel.innerHTML = '<option value="">扫描中（约 3 秒）...</option>';
      wifiScanCache = null;
      wifiScanReq = null;
      wifiSuggestFetch().catch(function() {
        if (sel) sel.innerHTML = '<option value="">扫描失败</option>';
      });
    }
    function wifiPick() {
      var v = document.getElementById('wifiScanSel').value;
      if (v) { document.getElementById('wifiSsidIn').value = v; document.getElementById('wifiPassIn').focus(); }
    }
    function wifiSave() {
      var s = document.getElementById('wifiSsidIn').value.trim();
      if (!s) {
        var error = document.getElementById('wifiCfgResult');
        setResult(error, 'result-box result-error', '请输入 WiFi 名称');
        document.getElementById('wifiSsidIn').focus();
        return;
      }
      if (!confirm('保存并重启接入 “' + s + '”？设备将重启约 15-20 秒。')) return;
      var r = document.getElementById('wifiCfgResult');
      setResult(r, 'result-box result-loading', '保存中，设备即将重启...');
      var body = 'ssid=' + encodeURIComponent(s) + '&pass=' + encodeURIComponent(document.getElementById('wifiPassIn').value);
      csrfFetch('/wificonfig', {method:'POST', cache:'no-store', headers:{'Content-Type':'application/x-www-form-urlencoded'}, body:body}).then(jsonOrThrow).then(function(d) {
        setResult(r, 'result-box ' + (d.success ? 'result-success' : 'result-error'), d.message);
      }).catch(function(){ setResult(r, 'result-box result-info', '设备正在重启，请连接目标 WiFi 后重新访问设备'); });
    }
    function buildWifiNetworks(nets) {
      nets = nets || [];
      var html = '';
      for (var i = 0; i < 5; i++) {
        var n = nets[i] || {};
        var has = !!n.ssid;
        html += '<details class="config-item" id="wifiNetwork' + i + '"' + (has ? '' : ' hidden') + '>';
        html += '<summary><span class="config-item-index">WiFi ' + (i + 1) + '</span><span class="config-item-name" id="wifiNetworkName' + i + '">' + htmlEsc(configItemName('wifi', n.ssid)) + '</span></summary><div class="config-item-body">';
        html += '<div class="form-group"><label class="form-label" for="wifiNetSsid' + i + '">WiFi 名称 (SSID)</label>';
        html += '<div class="wifi-suggest-wrap">';
        html += '<input class="form-input" type="text" name="wifi' + i + 'Ssid" id="wifiNetSsid' + i + '" value="' + htmlEsc(n.ssid || '') + '" placeholder="选择附近网络或手动输入" maxlength="32" autocomplete="off" onfocus="wifiSuggestOpen(' + i + ')" oninput="updateConfigItemName(\'wifi\',' + i + ',this.value);wifiSuggestOpen(' + i + ')" onblur="wifiSuggestClose(' + i + ')">';
        html += '<div class="wifi-suggest" id="wifiSuggest' + i + '" style="display:none;"></div></div>';
        html += '</div>';
        html += '<div class="form-group"><label class="form-label" for="wifiNetPass' + i + '">WiFi 密码</label><input class="form-input" type="password" name="wifi' + i + 'Pass" id="wifiNetPass' + i + '" value="" placeholder="' + (n.passSet ? '留空保持原密码' : '开放网络留空') + '" maxlength="64"></div>';
        html += '<div class="config-item-actions"><button type="button" class="btn btn-danger btn-sm" onclick="wifiNetClear(' + i + ')">删除网络</button></div></div></details>';
      }
      html += configListControls('wifi', nets.filter(function(n) { return !!n.ssid; }).length);
      return html;
    }
    function wifiNetClear(i) {
      var s = document.getElementById('wifiNetSsid' + i), p = document.getElementById('wifiNetPass' + i);
      if (s) s.value = '';
      if (p) { p.value = ''; p.placeholder = '密码'; }
      wifiSuggestClose(i);
      var item = document.getElementById('wifiNetwork' + i);
      if (item) { item.hidden = true; item.open = false; }
      updateConfigItemName('wifi', i, '');
      refreshConfigList('wifi');
      var btn = document.getElementById('wifiConfigAdd');
      if (btn) btn.focus();
      showToast('网络已移除，保存 WiFi 列表后生效', 'info');
    }
    // SSID 扫描候选：首次聚焦自动扫描一次并缓存，点“扫描”按钮会刷新缓存
    var wifiScanCache = null, wifiScanReq = null;
    function wifiSuggestFetch() {
      if (wifiScanCache) return Promise.resolve(wifiScanCache);
      if (!wifiScanReq) {
        wifiScanReq = fetch('/wifiscan?_=' + Date.now(), {cache:'no-store'}).then(jsonOrThrow).then(function(arr) {
          arr = Array.isArray(arr) ? arr : [];
          arr.sort(function(a, b){ return b.rssi - a.rssi; });
          wifiScanCache = arr;
          wifiScanFillSelect(arr);  // 任何来源的扫描都同步回填上方配网下拉
          return arr;
        }).catch(function(e){ wifiScanReq = null; throw e; });
      }
      return wifiScanReq;
    }
    function wifiSuggestOpen(i) {
      var box = document.getElementById('wifiSuggest' + i);
      var inp = document.getElementById('wifiNetSsid' + i);
      if (!box || !inp) return;
      box.style.display = 'block';
      if (!wifiScanCache) box.innerHTML = '<div class="wifi-suggest-empty">扫描中（约 3 秒）...</div>';
      wifiSuggestFetch().then(function(arr) {
        if (box.style.display === 'none') return;   // 等待期间已失焦
        var q = (inp.value || '').toLowerCase();
        var items = arr.filter(function(w){ return w.ssid && (!q || w.ssid.toLowerCase().indexOf(q) >= 0); });
        box.innerHTML = '';
        if (!items.length) {
          box.innerHTML = '<div class="wifi-suggest-empty">' + (arr.length ? '无匹配网络' : '未发现 WiFi') + '</div>';
          return;
        }
        items.forEach(function(w) {
          var d = document.createElement('div');
          d.className = 'wifi-suggest-item';
          var name = document.createElement('span'); name.textContent = w.ssid;
          var meta = document.createElement('span'); meta.className = 'ws-meta';
          meta.textContent = w.rssi + ' dBm · ' + (w.enc ? '加密' : '开放');
          d.appendChild(name); d.appendChild(meta);
          d.addEventListener('mousedown', function(e) {  // mousedown 先于 blur，选中不会被关闭吞掉
            e.preventDefault();
            inp.value = w.ssid;
            updateConfigItemName('wifi', i, w.ssid);
            box.style.display = 'none';
          });
          box.appendChild(d);
        });
      }).catch(function() {
        if (box.style.display !== 'none') box.innerHTML = '<div class="wifi-suggest-empty">扫描失败，请点“扫描”重试</div>';
      });
    }
    function wifiSuggestClose(i) {
      var box = document.getElementById('wifiSuggest' + i);
      if (box) box.style.display = 'none';
    }

    // ---- Config backup / OTA ----
    function doExport() { location.href = '/export'; }
    function doExportFull() {
      if (!confirm('完整导出会包含 WiFi、Web、SMTP、推送密钥及 SIM PIN/PUK 明文。确定继续？')) return;
      location.href = '/export?full=1';
    }
    function doImport() {
      var t = document.getElementById('importBox').value;
      if (!t.trim()) { showToast('请先粘贴配置备份', 'err'); return; }
      if (!confirm('确定导入配置？将覆盖当前设置。')) return;
      var r = document.getElementById('importResult');
      setResult(r, 'result-box result-loading', '导入中...');
      csrfFetch('/import', {method:'POST', cache:'no-store', headers:{'Content-Type':'text/plain'}, body:t}).then(jsonOrThrow).then(function(d){
        setResult(r, 'result-box ' + (d.success ? 'result-success' : 'result-error'), d.message);
      }).catch(function(e){ setResult(r, 'result-box result-error', '请求失败: ' + e); });
    }
    function doOta() {
      var f = document.getElementById('otaFile').files[0];
      var shaEl = document.getElementById('otaSha256');
      var sha256 = (shaEl && shaEl.value ? shaEl.value : '').trim().toLowerCase();
      if (!f) { showToast('请先选择 .bin 固件文件', 'err'); return; }
      if (sha256 && !/^[0-9a-f]{64}$/.test(sha256)) { showToast('SHA-256 应为 64 位十六进制字符串', 'err'); return; }
      if (!confirm('确定升级固件？升级过程中请勿断电。')) return;
      var r = document.getElementById('otaResult');
      setResult(r, 'result-box result-loading', '上传中，请勿断电...');
      var fd = new FormData(); fd.append('update', f, f.name);
      var url = '/update' + (sha256 ? ('?sha256=' + encodeURIComponent(sha256)) : '');
      csrfFetch(url, {method:'POST', cache:'no-store', body:fd}).then(jsonOrThrow).then(function(d){
        setResult(r, 'result-box ' + (d.success ? 'result-success' : 'result-error'), d.message);
      }).catch(function(){ setResult(r, 'result-box result-info', '设备可能正在重启，请稍后刷新'); });
    }

    // ---- 转发规则 可视化搭建器 ----
    var fwdRules = [];  // {type,pattern,chans{},email,drop,enabled}
    function parseFwdRules() {
      var raw = (document.getElementById('forwardRulesRaw') || {}).value || '';
      fwdRules = [];
      raw.split('\n').forEach(function(line) {
        if (!line.trim()) return;
        var p = line.split('\t'); if (p.length < 3) return;
        var r = { type: p[0], pattern: p[1], chans: {}, email: false, drop: false, enabled: (p.length > 3 ? p[3] : '1') !== '0' };
        (p[2] || '').split(',').forEach(function(t) { t = t.trim();
          if (t === 'drop') r.drop = true; else if (t === 'email') r.email = true; else if (/^[1-5]$/.test(t)) r.chans[t] = true; });
        fwdRules.push(r);
      });
    }
    function serializeRules() {
      var lines = fwdRules.map(function(r) {
        var a = []; if (r.drop) a.push('drop'); else { if (r.email) a.push('email'); for (var c = 1; c <= 5; c++) if (r.chans[c]) a.push(String(c)); }
        return r.type + '\t' + r.pattern + '\t' + a.join(',') + '\t' + (r.enabled ? '1' : '0');
      });
      var el = document.getElementById('forwardRulesRaw'); if (el) el.value = lines.join('\n');
    }
    function addRule() { fwdRules.push({ type: 'kw', pattern: '', chans: {}, email: true, drop: false, enabled: true }); renderRules(); }
    function delRule(i) { fwdRules.splice(i, 1); renderRules(); }
    function moveRule(i, dlt) { var j = i + dlt; if (j < 0 || j >= fwdRules.length) return; var t = fwdRules[i]; fwdRules[i] = fwdRules[j]; fwdRules[j] = t; renderRules(); }
    function renderRules() {
      serializeRules();
      var box = document.getElementById('rulesList'); if (!box) return;
      if (!fwdRules.length) { box.innerHTML = '<div class="msg-empty">暂无规则。点“添加规则”新建；不加规则时短信转发到全部启用通道。</div>'; return; }
      box.innerHTML = '';
      fwdRules.forEach(function(r, i) {
        var d = document.createElement('div'); d.className = 'push-channel rule-card';
        var typeOpts = [['kw','关键词(子串)'],['re','正文正则'],['from','发件人正则']].map(function(o){return '<option value="'+o[0]+'"'+(r.type===o[0]?' selected':'')+'>'+o[1]+'</option>';}).join('');
        var chans = ''; for (var c = 1; c <= 5; c++) chans += '<label style="margin-right:12px;font-size:12px;white-space:nowrap;"><input type="checkbox" data-ch="'+c+'"'+(r.chans[c]?' checked':'')+(r.drop?' disabled':'')+'> '+htmlEsc(chanName(c))+'</label>';
        d.innerHTML =
          '<div class="push-channel-header"><b style="font-family:var(--mono);color:var(--amber);">'+(i+1<10?'0':'')+(i+1)+'</b>'+
          '<label style="font-size:12px;"><input type="checkbox" class="rEn"'+(r.enabled?' checked':'')+'> 启用</label>'+
          '<span style="margin-left:auto;display:flex;gap:6px;">'+
          '<button type="button" class="btn btn-secondary btn-sm" data-a="up">↑</button>'+
          '<button type="button" class="btn btn-secondary btn-sm" data-a="dn">↓</button>'+
          '<button type="button" class="btn btn-danger btn-sm" data-a="del">删除</button></span></div>'+
          '<div class="rule-fields"><div class="form-group"><label class="form-label" for="ruleType'+i+'">匹配方式</label><select class="form-select rType" id="ruleType'+i+'">'+typeOpts+'</select></div>'+
          '<div class="form-group"><label class="form-label" for="rulePattern'+i+'">关键词 / 正则表达式</label><textarea class="form-textarea regex-input rPat" id="rulePattern'+i+'" rows="2" placeholder="如 验证码 或 ^(10086|10010)$" spellcheck="false" autocapitalize="off" autocomplete="off"></textarea></div></div>'+
          '<div class="form-group"><label class="form-label">命中后</label>'+
          '<label style="margin-right:14px;font-size:12px;color:var(--error);"><input type="checkbox" class="rDrop"'+(r.drop?' checked':'')+'> 丢弃(不转发)</label>'+
          '<label style="margin-right:12px;font-size:12px;"><input type="checkbox" class="rEmail"'+(r.email?' checked':'')+(r.drop?' disabled':'')+'> 邮件</label>'+chans+'</div>';
        d.querySelector('.rType').onchange = function(){ r.type = this.value; serializeRules(); };
        var pat = d.querySelector('.rPat'); pat.value = r.pattern; pat.oninput = function(){ r.pattern = this.value; serializeRules(); };
        d.querySelector('.rEn').onchange = function(){ r.enabled = this.checked; serializeRules(); };
        d.querySelector('.rDrop').onchange = function(){ r.drop = this.checked; renderRules(); };
        d.querySelector('.rEmail').onchange = function(){ r.email = this.checked; serializeRules(); };
        [].forEach.call(d.querySelectorAll('input[data-ch]'), function(cb){ cb.onchange = function(){ r.chans[this.getAttribute('data-ch')] = this.checked; serializeRules(); }; });
        d.querySelector('[data-a=up]').onclick = function(){ moveRule(i, -1); };
        d.querySelector('[data-a=dn]').onclick = function(){ moveRule(i, 1); };
        d.querySelector('[data-a=del]').onclick = function(){ delRule(i); };
        box.appendChild(d);
      });
    }
    // ---- 规则测试：匹配交给固件真实规则引擎，前端只折算当前可投递目标 ----
    function deliverTargets(useEmail, chanMask) {
      var c = webConfig || {}, arr = c.pushChannels || [];
      var out = [], skipped = [];
      for (var n = 1; n <= 5; n++) {
        if (!chanMask[n]) continue;
        if (!c.pushEnabled) skipped.push(chanName(n) + '(推送总开关已关)');
        else if (!(arr[n - 1] || {}).enabled) skipped.push(chanName(n) + '(通道未启用)');
        else out.push(chanName(n));
      }
      if (useEmail) {
        if (!c.emailEnabled) skipped.push('邮件(邮件转发已关)');
        else if (!c.emailConfigured) skipped.push('邮件(SMTP 未配置齐全)');
        else out.push('邮件');
      }
      return { out: out, skipped: skipped };
    }
    function testRules() {
      serializeRules();
      var from = (document.getElementById('rtFrom').value || '').trim();
      var text = document.getElementById('rtText').value || '';
      var r = document.getElementById('rtResult');
      if (!text && !from) { setResult(r, 'result-box result-error', '请先填写测试发件人或正文'); return; }
      setResult(r, 'result-box result-loading', '按设备实际规则测试中...');
      var raw = (document.getElementById('forwardRulesRaw') || {}).value || '';
      var body = new URLSearchParams();
      body.append('rules', raw); body.append('sender', from); body.append('text', text);
      csrfFetch('/testrule', {method:'POST', cache:'no-store', headers:{'Content-Type':'application/x-www-form-urlencoded'}, body:body})
        .then(jsonOrThrow).then(function(result) {
        var index = result.ruleIndex || 0;
        if (result.matched && result.drop) {
          setResult(r, 'result-box result-error', '命中规则 ' + index + ' → 丢弃(不转发)');
          return;
        }
        var selected = {};
        if (result.matched) {
          for (var c = 1; c <= 5; c++) selected[c] = !!(result.chMask & (1 << (c - 1)));
        } else {
          for (var n = 1; n <= 5; n++) selected[n] = true;
        }
        var d = deliverTargets(result.matched ? !!result.email : true, selected);
        var prefix = result.matched ? ('命中规则 ' + index + ' → ') : '未命中任何规则 → ';
        var msg = prefix + (d.out.length ? (result.matched ? '实际转发到：' : '按默认策略实际转发到：') + d.out.join('、') : '没有可用转发目标(该短信不会被转发)');
        if (d.skipped.length) msg += '；跳过：' + d.skipped.join('、');
        setResult(r, 'result-box ' + (d.out.length ? (result.matched ? 'result-success' : 'result-info') : 'result-error'), msg);
      }).catch(function(e) {
        setResult(r, 'result-box result-error', '规则测试失败：' + (e && e.message ? e.message : '设备未返回有效结果'));
      });
    }

    // ---- 短信详情抽屉(点击展开) ----
    function openMsgDrawer(id) {
      var arr = window.__msgCache || [], box = window.__msgBox || 'recv', m = null;
      for (var i = 0; i < arr.length; i++) if (arr[i].id === id) { m = arr[i]; break; }
      if (!m) return;
      var drawerBody = document.getElementById('drawerBody');
      var drawer = document.getElementById('msgDrawer');
      var bg = document.getElementById('drawerBg');
      if (!drawerBody || !drawer || !bg) return;
      var sent = (box === 'sent');
      var who = sent ? (m.target || '(未知)') : (m.sender || '(未知)');
      var otpHit = sent ? null : otpExtractMatch(m.text || '');
      var otp = otpHit ? otpHit.code : '';
      var statusText = sent ? (m.ok ? '发送成功' : '发送失败') : inboxStatusInfo(m).text;
      var h = '<div class="dk">' + (sent ? '目标' : '发件人') + '</div>' +
              '<div class="dv">' + htmlEsc(who) + ' <span class="msg-chip" id="drawerCopyWho" style="cursor:pointer;">复制号码</span></div>';
      h += '<div class="dk">时间</div><div class="dv">' + fmtEpochFull(sent ? m.sent : m.recv) + '</div>';
      h += '<div class="dk">状态</div><div class="dv">' + statusText + '</div>';
      h += '<div class="dk">正文长度</div><div class="dv">' + String((m.text || '').length) + ' 字符</div>';
      if (otp) h += '<div class="dk">验证码</div><div class="dv"><span class="otpcode" onclick="copyText(\'' + otp + '\')">' + otp + '</span></div>';
      h += '<div class="dfull">' + formatSmsBodyHtml(m.text || '', otpHit) + '</div><div class="btn-row">';
      if (!sent) h += '<button class="btn btn-primary btn-sm" onclick="resendMsg(' + id + ')">重发转发</button>';
      if (sent) h += '<button class="btn btn-primary btn-sm" id="drawerSendAgain">再发一次</button>';
      h += '<button class="btn btn-danger btn-sm" onclick="deleteMsg(' + id + ', ' + (sent ? 'true' : 'false') + ')">删除</button>';
      h += '<button class="btn btn-secondary btn-sm" id="drawerCopyFull">复制全文</button></div><div class="result-box" id="drawerRes"></div>';
      drawerBody.innerHTML = h;
      var cf = document.getElementById('drawerCopyFull'); if (cf) cf.onclick = function(){ copyText(m.text || ''); };
      var cw = document.getElementById('drawerCopyWho'); if (cw) cw.onclick = function(){ copyText(who); };
      // 已发送短信一键回填到发送弹窗，改两个字就能再发
      var sa = document.getElementById('drawerSendAgain');
      if (sa) sa.onclick = function() {
        closeMsgDrawer();
        openSmsModal();
        var p = document.getElementById('smsPhone');
        var c = document.getElementById('smsContent');
        if (p) p.value = m.target || '';
        if (c) { c.value = m.text || ''; updateCount(c); }
      };
      drawer.classList.add('show');
      bg.classList.add('show');
    }
    function closeMsgDrawer() {
      var drawer = document.getElementById('msgDrawer');
      var bg = document.getElementById('drawerBg');
      if (drawer) drawer.classList.remove('show');
      if (bg) bg.classList.remove('show');
    }
    // Esc 关闭抽屉/发短信弹窗
    document.addEventListener('keydown', function(e) {
      if (e.key === 'Escape') { closeMsgDrawer(); closeSmsModal(); }
    });
    function resendMsg(id) {
      var r = document.getElementById('drawerRes'); if (!r) return;
      setResult(r, 'result-box result-loading', '重发中...');
      csrfFetch('/resend?id=' + id, { method: 'POST', cache:'no-store' }).then(jsonOrThrow).then(function(d) {
        setResult(r, 'result-box ' + (d.success ? 'result-success' : 'result-error'), d.message);
      }).catch(function(e){ setResult(r, 'result-box result-error', '请求失败: ' + e); });
    }
    function deleteMsg(id, isSent) {
      if (!confirm(isSent ? '确定删除这条已发送记录？' : '确定删除这条短信？')) return;
      var url = '/delete?id=' + id + (isSent ? '&box=sent' : '');
      csrfFetch(url, { method: 'POST', cache:'no-store' }).then(jsonOrThrow).then(function(d) {
        if (d.success) { showToast(d.message || '短信已删除', 'ok'); closeMsgDrawer(); loadMessages(); }
        else { var r = document.getElementById('drawerRes'); if (r) { setResult(r, 'result-box result-error', d.message); } }
      }).catch(function(e){ var r = document.getElementById('drawerRes'); if (r) { setResult(r, 'result-box result-error', '请求失败: ' + e); } });
    }
    // ---- 概览：最新接收 / 验证码 hero ----
    var latestOtpLoading = false, latestOtpTimer = null;
    function loadLatestOtp() {
      if (!panelActive('overview')) return;
      if (latestOtpLoading) return;
      latestOtpLoading = true;
      // 同 refreshLog：挂死请求不能永久卡住轮询闸门
      var ctrl = window.AbortController ? new AbortController() : null;
      var opt = {cache:'no-store'};
      if (ctrl) opt.signal = ctrl.signal;
      var timeoutId = setTimeout(function() {
        if (ctrl) ctrl.abort();
        else latestOtpLoading = false;
      }, 8000);
      fetch('/messages?limit=1&_=' + Date.now(), opt).then(jsonOrThrow).then(function(arr) {
        if (!panelActive('overview')) return;
        var card = document.getElementById('otpHeroCard');
        if (!card) return;
        if (!Array.isArray(arr) || !arr.length) { card.style.display = 'none'; return; }
        var m = arr[0], otp = otpExtract(m.text || '');
        var from = document.getElementById('ohFrom');
        var text = document.getElementById('ohText');
        var when = document.getElementById('ohWhen');
        var code = document.getElementById('ohCode');
        if (!from || !text || !when || !code) return;
        from.textContent = m.sender || '(未知)';
        text.textContent = m.text || '';
        when.textContent = fmtEpoch(m.recv) + (m.fwd ? '　已处理' : '　待处理');
        if (otp) { code.textContent = otp; code.onclick = function(){ copyText(otp, code); }; code.style.display = ''; } else { code.style.display = 'none'; }
        card.style.display = '';
        if (!m.fwd && panelActive('overview')) latestOtpTimer = setTimeout(loadLatestOtp, 1500);  // 刚入库时转发拆分可能下一帧才标记完成
      }).catch(function(){}).then(function(){ clearTimeout(timeoutId); latestOtpLoading = false; });
    }

    document.addEventListener('DOMContentLoaded', function() {
      switchPanel(panelFromHash());
    });
    // 操作反馈集中到右上角；保留原结果节点作为状态缓存，避免改变已有 ID 契约。
    function setResult(el, className, message) {
      if (el) { el.className = className; el.textContent = message || ''; el.hidden = true; }
      if (!message) return;
      var kind = /result-error/.test(className) ? 'err' : /result-loading/.test(className) ? 'loading' : /result-info/.test(className) ? 'info' : 'ok';
      showToast(message, kind);
    }
    // ---- 统一右上角 toast：成功、失败、过程与校验提示共用，支持关闭与长文本。 ----
    function showToast(msg, kind) {
      kind = kind || 'ok';
      var t = document.getElementById('saveToast');
      if (!t) {
        t = document.createElement('div'); t.id = 'saveToast';
        var icon = document.createElement('span'); icon.className = 'toast-icon'; icon.setAttribute('aria-hidden', 'true');
        var message = document.createElement('span'); message.className = 'toast-message';
        var close = document.createElement('button'); close.type = 'button'; close.className = 'toast-close'; close.textContent = '×'; close.setAttribute('aria-label', '关闭提示');
        close.onclick = function(){ clearTimeout(window.__toastT); t.classList.remove('show'); };
        t.appendChild(icon); t.appendChild(message); t.appendChild(close);
        t._icon = icon; t._message = message;
        document.body.appendChild(t);
      }
      t.setAttribute('role', kind === 'err' ? 'alert' : 'status');
      t.setAttribute('aria-atomic', 'true');
      t._icon.textContent = {ok: '✓', err: '!', info: 'i', loading: '…'}[kind] || 'i';
      t._message.textContent = String(msg || '').replace(/^[✓✗]\s*/, '');
      t.className = 'save-toast ' + kind + ' show';
      clearTimeout(window.__toastT);
      // 过程提示不自动消失；失败与长结果保留更久，避免尚未读完就隐藏。
      if (kind !== 'loading') window.__toastT = setTimeout(function() { t.classList.remove('show'); }, kind === 'err' || String(msg).length > 120 ? 8000 : 5000);
    }
    // ---- 设置表单 AJAX 原地保存：拦截所有 /save 表单，不再整页跳转 ----
    function showSaved(ok, msg) {
      showToast(msg || (ok ? '✓ 已保存' : '✗ 保存失败'), ok ? 'ok' : 'err');
    }
    function fetchSaveWithTimeout(body) {
      var ctrl = window.AbortController ? new AbortController() : null;
      var opt = { method: 'POST', cache: 'no-store', body: body };
      if (ctrl) opt.signal = ctrl.signal;
      var timer = setTimeout(function() { if (ctrl) ctrl.abort(); }, 12000);
      return csrfFetch('/save', opt).then(function(r) {
        clearTimeout(timer);
        return r;
      }, function(e) {
        clearTimeout(timer);
        throw e;
      });
    }
    // 记录用户编辑，即使开关来回切换回原值，迟到的状态请求也不应重写它。
    function markEditedField(e) {
      if (e.target) e.target._editVersion = (e.target._editVersion || 0) + 1;
    }
    document.addEventListener('input', markEditedField, true);
    document.addEventListener('change', markEditedField, true);
    document.addEventListener('submit', function(e) {
      var f = e.target;
      if (!f || f.getAttribute('action') !== '/save') return;
      e.preventDefault();             // 阻止整页跳转；规则表单在此处再同步一次，避免事件顺序差异
      if (f.dataset.saving === '1') return;
      if ((f.id === 'kaForm' && !document.getElementById('kaFormFlag')) ||
          (f.id === 'stForm' && !document.getElementById('stFormFlag'))) {
        showSaved(false, '✗ 状态未加载完成，请刷新后再保存');
        return;
      }
      f.dataset.saving = '1';
      if (f.querySelector('#forwardRulesRaw')) serializeRules();
      var fd = new FormData(f);
      var body = new URLSearchParams();                  // 关键：用 urlencoded 而非 FormData(multipart)——
      fd.forEach(function(v, k){ body.append(k, v); });  // ESP32 WebServer 对 multipart 大表单会卡/超时致"网络错误"
      body.append('ajax', '1');
      var passChanged = (fd.get('webPass') || '') !== '';
      var savedStRevision = stRevision;
      var btn = f.querySelector('button[type="submit"]'), old = btn ? btn.textContent : '';
      if (btn) { btn.disabled = true; btn.textContent = '保存中…'; }
      var attempt = function(n) {
        return fetchSaveWithTimeout(body).then(function(r) {
          if (!r.ok) {
            showSaved(false, '✗ 保存失败 (' + r.status + ')');
            return;
          }
          return ensureConfig(true).catch(function(){ return null; }).then(function() {
            if (f.id === 'stForm' && savedStRevision === stRevision && f === document.getElementById('stForm')) {
              stDirty = false;
              stShow(0, document.getElementById('stTask0').style.display !== 'none');
            }
            showSaved(true, passChanged ? '✓ 已保存，账号密码已更新' : '✓ 已保存');
          });
        }).catch(function() {
          if (n > 0) return new Promise(function(res){ setTimeout(res, 700); }).then(function(){ return attempt(n - 1); });  // 连接抖动自动重试
          showSaved(false, '✗ 网络错误（已重试，请稍后再点保存）');
        });
      };
      var done = function() { f.dataset.saving = '0'; if (btn) { btn.disabled = false; btn.textContent = old; } };
      attempt(1).then(done, done);
    });
