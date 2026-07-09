/*
 * K230 中继服务器 v3.0 - 带 raw BGR 转码
 */
const express = require('express');
const http = require('http');
const { WebSocketServer } = require('ws');
const NodeMediaServer = require('node-media-server');
const path = require('path');
const fs = require('fs');
const { spawn } = require('child_process');

const HTTP_PORT = 8080;
const RTMP_PORT = 1935;
const FLV_HTTP_PORT = 8000;

// Find ffmpeg
let ffmpegPath = 'ffmpeg';
const wingetBase = process.env.LOCALAPPDATA + '\\Microsoft\\WinGet\\Packages';
if (fs.existsSync(wingetBase)) {
  const dirs = fs.readdirSync(wingetBase).filter(d => d.startsWith('Gyan.FFmpeg_'));
  for (const d of dirs) {
    const exe = path.join(wingetBase, d, 'ffmpeg-8.1.1-full_build', 'bin', 'ffmpeg.exe');
    if (fs.existsSync(exe)) { ffmpegPath = exe; break; }
  }
}

// Node-Media-Server
const nmsConfig = {
  rtmp: { port: RTMP_PORT, chunk_size: 60000, gop_cache: true, ping: 30, ping_timeout: 60 },
  http: { port: FLV_HTTP_PORT, mediaroot: path.join(__dirname, 'media'), allow_origin: '*' }
};
const nms = new NodeMediaServer(nmsConfig);
nms.on('prePublish', (id, streamPath, args) => console.log('[RTMP] Stream: ' + streamPath));
nms.run();

// Express
const app = express();
const server = http.createServer(app);
app.use(express.static(path.join(__dirname, 'public')));
app.use(express.json());

// Health
app.get('/api/health', (req, res) => res.json({ status: 'ok', k230Online: k230Socket !== null, flvStreamUrl: `http://<IP>:${FLV_HTTP_PORT}/live/stream.flv` }));

// Snapshot
app.get('/api/snapshot', (req, res) => {
  const file = path.join(__dirname, 'snapshot.jpg');
  if (fs.existsSync(file)) res.sendFile(file);
  else res.status(404).json({ error: 'no snapshot' });
});

// MJPEG stream
const mjpegClients = new Set();
app.get('/api/video', (req, res) => {
  res.writeHead(200, { 'Content-Type': 'multipart/x-mixed-replace; boundary=--K230FRAME', 'Cache-Control': 'no-cache', 'Connection': 'close' });
  mjpegClients.add(res);
  req.on('close', () => mjpegClients.delete(res));
});

// Frame push - accepts JPEG or raw BGR
app.post('/api/push_frame', express.raw({ type: ['image/jpeg', 'application/octet-stream'], limit: '10mb' }), (req, res) => {
  if (!req.body || req.body.length < 500) { res.json({ ok: false }); return; }
  const ct = req.get('Content-Type') || '';
  let jpegBuf = req.body;

  // Convert raw BGR to JPEG via ffmpeg
  let converted = false;
  if (ct.includes('octet-stream') || req.body.length > 50000) {
    const tmpRaw = path.join(__dirname, 'f.raw');
    const tmpJpg = path.join(__dirname, 'f.jpg');
    try {
      fs.writeFileSync(tmpRaw, req.body);
      const sz = req.body.length;
      const vsize = '160x90';
      const { execSync } = require('child_process');
      execSync('"' + ffmpegPath + '" -y -f rawvideo -pixel_format bgr24 -video_size ' + vsize + ' -i "' + tmpRaw + '" -vframes 1 -q:v 5 "' + tmpJpg + '" 2>nul', { timeout: 2000 });
      if (fs.existsSync(tmpJpg) && fs.statSync(tmpJpg).size > 500) {
        jpegBuf = fs.readFileSync(tmpJpg);
        converted = true;
      }
    } catch (e) {}
    try { fs.unlinkSync(tmpRaw); } catch (e) {}
    try { fs.unlinkSync(tmpJpg); } catch (e) {}
  }
  if (!converted && ct.includes('octet-stream')) { res.json({ ok: false, reason: 'convert failed' }); return; }

  if (!jpegBuf || jpegBuf.length < 500) { res.json({ ok: false }); return; }

  // Save snapshot
  fs.writeFileSync(path.join(__dirname, 'snapshot.jpg'), jpegBuf);

  // Push to MJPEG clients
  for (const c of mjpegClients) {
    try {
      c.write('--K230FRAME\r\nContent-Type: image/jpeg\r\nContent-Length: ' + jpegBuf.length + '\r\n\r\n');
      c.write(jpegBuf);
      c.write('\r\n');
    } catch (e) { mjpegClients.delete(c); }
  }
  res.json({ ok: true, clients: mjpegClients.size });
});

// WebSocket
const wss = new WebSocketServer({ server });
let k230Socket = null, mpSocket = null;
wss.on('connection', (ws, req) => {
  const urlObj = new URL(req.url, 'http://localhost');
  (urlObj.searchParams.get('client') === 'k230') ? handleK230(ws) : handleMiniProgram(ws);
});
function handleK230(ws) { k230Socket = ws; ws.on('close', () => k230Socket = null); }
function handleMiniProgram(ws) {
  mpSocket = ws;
  ws.send(JSON.stringify({ type: 'device_status', online: k230Socket !== null, model: 'falldown_detect' }));
  ws.on('message', (data) => {
    try {
      const msg = JSON.parse(data.toString());
      if (msg.type === 'stream_start') {
        console.log('[MP] Stream requested');
        if (k230Socket) k230Socket.send(JSON.stringify({ type: 'start_stream' }));
        ws.send(JSON.stringify({ type: 'model_status', status: '运行中(推流)' }));
      } else if (msg.type === 'stream_stop') {
        console.log('[MP] Stream stopped');
        if (k230Socket) k230Socket.send(JSON.stringify({ type: 'stop_stream' }));
        ws.send(JSON.stringify({ type: 'model_status', status: '运行中' }));
      } else if (k230Socket) {
        k230Socket.send(JSON.stringify(msg));
      }
    } catch(e) {}
  });
  ws.on('close', () => mpSocket = null);
}

// Fall Alert endpoint (K230 Linux side POSTs here)
app.post('/api/fall_alert', express.json(), (req, res) => {
  const alert = { type: 'fall_alert', time: new Date().toISOString(), confidence: req.body.confidence || 0, image: req.body.image || '' };
  console.log('[FALL ALERT]', alert);
  // Forward to mini-program
  if (mpSocket && mpSocket.readyState === 1) {
    mpSocket.send(JSON.stringify(alert));
  }
  // Also save alert image if provided
  if (req.body.image_data) {
    fs.writeFileSync(path.join(__dirname, 'fall_alert.jpg'), Buffer.from(req.body.image_data, 'base64'));
  }
  res.json({ ok: true });
});

// Recording endpoint
app.post('/api/recording', express.raw({ type: 'application/gzip', limit: '50mb' }), (req, res) => {
  const name = req.query.name || ('fall_' + Date.now());
  const dir = path.join(__dirname, 'recordings');
  if (!fs.existsSync(dir)) fs.mkdirSync(dir);
  const file = path.join(dir, name + '.tar.gz');
  fs.writeFileSync(file, req.body);
  console.log('[Record] Saved:', name, req.body.length, 'bytes');
  res.json({ ok: true, name });
});

app.get('/api/recordings', (req, res) => {
  const dir = path.join(__dirname, 'recordings');
  if (!fs.existsSync(dir)) return res.json([]);
  const list = fs.readdirSync(dir).filter(f => f.endsWith('.tar.gz')).map(f => ({
    name: f.replace('.tar.gz',''), time: fs.statSync(path.join(dir,f)).mtime.toISOString(), size: fs.statSync(path.join(dir,f)).size
  }));
  res.json(list);
});

// Start
setTimeout(() => server.listen(HTTP_PORT, () => {
  console.log('K230 Server v3.0  http://localhost:' + HTTP_PORT);
  console.log('MJPEG: http://localhost:' + HTTP_PORT + '/api/video');
  console.log('Snapshot: http://localhost:' + HTTP_PORT + '/api/snapshot');
}), 500);
