// 长者守护 — AI 摔倒检测 + 远程陪伴 + 环境感知
// 面向场景：子女远程守护独居老人

App({
  globalData: {
    // ========== 服务器 ==========
    serverHost: '10.20.158.49',
    serverPort: wx.getStorageSync('serverPort') || 8080,
    flvPort: wx.getStorageSync('flvPort') || 8000,
    videoStreamUrl: '',
    wsUrl: '',
    wsConnected: false,
	    recordings: [],

    // ========== 设备 ==========
    deviceOnline: false,

    // ========== 环境 ==========
    temperature: '--',
    humidity: '--',

    // ========== 告警 ==========
    fallAlertActive: false,
    lastFallEvent: null,
    fallHistory: [],  // 摔倒历史记录

    // ========== 音频 ==========
    audioPlaying: false,

    // ========== 通知中心 ==========
    unreadCount: 0,           // 未读消息角标
    notifications: [],        // { id, type, title, body, time, read }
  },

  onLaunch() {
    // 强制开启调试模式（绕过手机端域名校验）
    // wx.setEnableDebug disabled - no debug panel covering UI
    try {
      this.buildUrls();
      this.loadData();
      console.log('[App] launched OK, debug enabled');
    } catch(e) {
      console.error('[App] launch error:', e);
    }
  },

  onError(err) {
    console.error('[App] global error:', err);
  },

  buildUrls() {
    const h = this.globalData.serverHost;
    const fp = this.globalData.flvPort;
    const p = this.globalData.serverPort;
    this.globalData.hlsUrl = `http://${h}:${p}/hls/stream.m3u8`;
    this.globalData.flvUrl = `http://${h}:${fp}/live/stream.flv`;
    this.globalData.snapshotUrl = `http://${h}:${p}/api/snapshot?t=`;
    this.globalData.wsUrl = `ws://${h}:${p}/ws`;
  },

  updateServer(host, port, flvPort) {
    this.globalData.serverHost = host;
    this.globalData.serverPort = port;
    if (flvPort !== undefined) this.globalData.flvPort = flvPort;
    this.buildUrls();
  },

  // ========== 音频 ==========
  initAudioContext() {
    this.innerAudioContext = wx.createInnerAudioContext();
    this.innerAudioContext.autoplay = true;
    this.innerAudioContext.obeyMuteSwitch = false;
  },

  playAudio(arrayBuffer) {
    if (this.globalData.audioPlaying) return;
    this.globalData.audioPlaying = true;
    const wav = this.pcmToWav(arrayBuffer, 16000, 16, 1);
    const path = `${wx.env.USER_DATA_PATH}/audio_${Date.now()}.wav`;
    const fs = wx.getFileSystemManager();
    fs.writeFile({
      filePath: path, data: wav,
      success: () => { this.innerAudioContext.src = path; this.innerAudioContext.play(); },
    });
    this.innerAudioContext.onEnded(() => { this.globalData.audioPlaying = false; });
    this.innerAudioContext.onError(() => { this.globalData.audioPlaying = false; });
  },

  pcmToWav(pcm, sr, bd, ch) {
    const dl = pcm.byteLength, buf = new ArrayBuffer(44 + dl), v = new DataView(buf);
    const ws = (o, s) => { for (let i = 0; i < s.length; i++) v.setUint8(o + i, s.charCodeAt(i)); };
    ws(0, 'RIFF'); v.setUint32(4, 36 + dl, true); ws(8, 'WAVE'); ws(12, 'fmt ');
    v.setUint32(16, 16, true); v.setUint16(20, 1, true); v.setUint16(22, ch, true);
    v.setUint32(24, sr, true); v.setUint32(28, sr * ch * bd / 8, true);
    v.setUint16(32, ch * bd / 8, true); v.setUint16(34, bd, true);
    ws(36, 'data'); v.setUint32(40, dl, true);
    new Uint8Array(buf).set(new Uint8Array(pcm), 44);
    return buf;
  },

  // ========== 通知中心 ==========
  addNotification(opts) {
    const n = {
      id: Date.now(),
      type: opts.type,       // fall | person | system
      title: opts.title,
      body: opts.body,
      time: new Date().toISOString(),
      timestamp: Date.now(),
      read: false,
      image: opts.image || '',
      confidence: opts.confidence || 0,
      resolved: false,
    };
    this.globalData.notifications.unshift(n);
    this.globalData.unreadCount = this.globalData.notifications.filter(x => !x.read).length;
    if (this.globalData.notifications.length > 300) {
      this.globalData.notifications = this.globalData.notifications.slice(0, 300);
    }
    // 摔倒事件同步写入历史
    if (opts.type === 'fall') {
      this.globalData.fallHistory.unshift(n);
      if (this.globalData.fallHistory.length > 200) {
        this.globalData.fallHistory = this.globalData.fallHistory.slice(0, 200);
      }
    }
    this.saveData();

    // 震动提醒
    wx.vibrateLong({ fail() {} });
  },

  markNotificationRead(id) {
    const n = this.globalData.notifications.find(x => x.id === id);
    if (n && !n.read) { n.read = true; this.updateUnread(); this.saveData(); }
  },

  markAllRead() {
    this.globalData.notifications.forEach(n => n.read = true);
    this.updateUnread();
    this.saveData();
  },

  resolveNotification(id) {
    const n = this.globalData.notifications.find(x => x.id === id);
    if (n) { n.resolved = true; this.saveData(); }
  },

  resolveFallEvent(id) {
    const e = this.globalData.fallHistory.find(x => x.id === id);
    if (e) { e.resolved = true; this.saveData(); }
    // 同步更新通知中心
    const n = this.globalData.notifications.find(x => x.id === id);
    if (n) { n.resolved = true; }
  },

  updateUnread() {
    this.globalData.unreadCount = this.globalData.notifications.filter(x => !x.read).length;
  },

  // ========== 持久化 ==========
  loadData() {
    try {
      this.globalData.notifications = wx.getStorageSync('notifications') || [];
      this.globalData.fallHistory = wx.getStorageSync('fall_history') || [];
      this.updateUnread();
    } catch { this.globalData.notifications = []; }
  },

  saveData() {
    try {
      wx.setStorageSync('notifications', this.globalData.notifications);
      wx.setStorageSync('fall_history', this.globalData.fallHistory);
    } catch {}
  },
});
