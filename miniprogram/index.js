// 长者守护 — 首页
var app = getApp();

function SW() {
  var t = this;
  t.ws = null; t.url = '';
  t.onOpen = t.onClose = t.onError = t.onMessage = null;
  t.connect = function(u) { t.url = u; dc(); };
  function dc() {
    t.ws = wx.connectSocket({ url: t.url, success: function(){} });
    t.ws.onOpen(function() { if (t.onOpen) t.onOpen(); });
    t.ws.onClose(function() { if (t.onClose) t.onClose(); setTimeout(dc, 2000); });
    t.ws.onError(function(e) { if (t.onError) t.onError(e); });
    t.ws.onMessage(function(r) {
      if (typeof r.data === 'string') {
        try { var m = JSON.parse(r.data); if (t.onMessage) t.onMessage(m); } catch(e) {}
      }
    });
  }
  t.sendJson = function(d) { if (t.ws) t.ws.send({ data: JSON.stringify(d) }); };
  t.close = function() { if (t.ws) { t.ws.close(); t.ws = null; } };
}

Page({
  data: {
    deviceOnline: false, fallActive: false, lastFallTime: '', lastFallConf: '',
    unreadCount: 0,
    snapshotUrl: '', streaming: false, fullscreen: false,
    fps: '--', modelStatus: '',
    personInView: false, temperature: '--', humidity: '--',
    audioPlaying: false, isTalking: false, currentTime: '',
  },
  ws: null, timer: null, _loading: false, _fpsTimes: [],

  onLoad() {
    var that = this;
    var base = app.globalData.snapshotUrl;

    // Stream frames (base64 preload, no flash)
    var loading = false;
    this._snapTimer = setInterval(function() {
      if (!that.data.streaming || loading) return;
      loading = true;
      wx.request({
        url: base + Date.now(), responseType: 'arraybuffer',
        success: function(res) {
          if (res.statusCode === 200 && res.data && res.data.byteLength > 500) {
            var b64 = wx.arrayBufferToBase64(res.data);
            that.setData({ snapshotUrl: 'data:image/jpeg;base64,' + b64 });
          }
        },
        complete: function() { loading = false; }
      });
    }, 60);

    // WebSocket
    this.ws = new SW();
    this.ws.onOpen = function() {
      app.globalData.wsConnected = true;
      that.setData({ deviceOnline: true, modelStatus: '运行中' });
    };
    this.ws.onClose = function() { app.globalData.wsConnected = false; that.setData({ deviceOnline: false }); };
    this.ws.onMessage = function(msg) { that.handleMsg(msg); };
    this.ws.connect(app.globalData.wsUrl);

    this.updateClock();
    this.timer = setInterval(function() { that.updateClock(); }, 60000);
  },

  // ===== 全屏 =====
  onEnterFs: function() {
    if (!this.data.streaming) return;
    wx.setPageOrientation({ orientation: 'landscape' });
    this.setData({ fullscreen: true });
  },
  onExitFs: function() {
    wx.setPageOrientation({ orientation: 'auto' });
    this.setData({ fullscreen: false });
  },

  // ===== 连接/断开推流 =====
  onToggleStream: function() {
    var that = this;
    if (this.data.streaming) {
      // Disconnect
      this.ws.sendJson({ type: 'stream_stop' });
      this.setData({ streaming: false, fps: '--' });
    } else {
      // Connect
      this.ws.sendJson({ type: 'stream_start' });
      this.setData({ streaming: true });
      this._fpsTimes = [];
    }
  },

  onShow: function() {
    this.setData({ unreadCount: app.globalData.unreadCount, fallActive: app.globalData.fallAlertActive });
  },
  onUnload: function() {
    if (this.timer) clearInterval(this.timer);
    if (this._snapTimer) clearInterval(this._snapTimer);
    if (this.ws) this.ws.close();
  },

  // ===== WS 消息处理 =====
  handleMsg: function(msg) {
    var that = this;
    switch (msg.type) {
      case 'fall_alert':
        var time = that.now();
        app.globalData.fallAlertActive = true;
        app.addNotification({
          type: 'fall', title: '检测到疑似摔倒',
          body: '时间：' + time + ' 置信度：' + (msg.confidence * 100).toFixed(0) + '%',
          image: msg.image || '', confidence: msg.confidence || 0
        });
        // Save snapshot to recordings
        var recs = app.globalData.recordings || [];
        recs.unshift({
          id: Date.now(), name: '摔倒 ' + time,
          time: time, type: 'fall', thumb: that.data.snapshotUrl,
          conf: ((msg.confidence || 0) * 100).toFixed(0) + '%'
        });
        if (recs.length > 100) recs.length = 100;
        app.globalData.recordings = recs;
        try { wx.setStorageSync('recordings', recs); } catch(e) {}
        this.setData({
          fallActive: true,
          lastFallTime: time,
          lastFallConf: '置信度 ' + ((msg.confidence || 0) * 100).toFixed(0) + '%',
          unreadCount: app.globalData.unreadCount
        });
        wx.vibrateLong({ fail: function(){} });
        break;

      case 'person_detected':
        this.setData({ personInView: true });
        clearTimeout(this._personTimer);
        this._personTimer = setTimeout(function() { that.setData({ personInView: false }); }, 5000);
        break;

      case 'person_left': this.setData({ personInView: false }); break;
      case 'env_data': this.setData({ temperature: msg.temperature, humidity: msg.humidity }); break;
      case 'device_status': this.setData({ deviceOnline: msg.online }); break;
      case 'audio_end': this.setData({ audioPlaying: false }); break;
      case 'snapshot_result': if (msg.url) wx.previewImage({ urls: [msg.url] }); break;
      case 'model_status': this.setData({ modelStatus: msg.status }); break;
    }
  },

  // ===== 对讲 =====
  onListenDown: function() { this.ws.sendJson({ type: 'listen_start' }); },
  onListenUp: function() { this.ws.sendJson({ type: 'listen_stop' }); },
  onTalkDown: function() { this.setData({ isTalking: true }); this.ws.sendJson({ type: 'talk_start' }); },
  onTalkUp: function() { this.setData({ isTalking: false }); this.ws.sendJson({ type: 'talk_stop' }); },

  onResolveAlert: function() { app.globalData.fallAlertActive = false; this.setData({ fallActive: false }); },
  onSnapshot: function() { this.ws.sendJson({ type: 'snapshot' }); },
  onOpenNotifications: function() { wx.navigateTo({ url: '/pages/notifications/notifications' }); },
  onGoSettings: function() { wx.navigateTo({ url: '/pages/settings/settings' }); },
  onGoRecordings: function() { wx.navigateTo({ url: '/pages/recordings/recordings' }); },

  updateClock: function() {
    var d = new Date();
    this.setData({ currentTime: ('0' + d.getHours()).slice(-2) + ':' + ('0' + d.getMinutes()).slice(-2) });
  },
  now: function() {
    var d = new Date();
    return (d.getMonth() + 1) + '-' + d.getDate() + ' ' + d.getHours() + ':' + ('0' + d.getMinutes()).slice(-2);
  },
});

