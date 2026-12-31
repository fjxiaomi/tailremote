import { inputSender } from './input-sender.js';

const $ = id => document.getElementById(id);
const video = $('screen');
const app = location.pathname.split('/').pop();
$('app').textContent = $('name').textContent = app;
let current = null;
const keys = new Set();
const buttons = new Set();
let lastPoint = null;

// 会话租约只存在于当前页面内存，每次断开只释放本次协商成功的连接。
function releaseLease(lease) {
  if (lease) fetch(`/app/${app}/session`, {
    method: 'DELETE', headers: { 'X-App-Lease': lease }, keepalive: true,
  }).catch(() => {});
}

function send(event) {
  const s = current;
  if (s?.ready && s.channel.readyState === 'open') s.send(event);
}

// 页面失焦、切换输入方式或断开时，向原会话补齐释放消息，避免拖拽或移动键卡住。
function releaseInput() {
  for (const code of keys) send({ type: 'key', action: 'up', code });
  for (const button of buttons) send({ type: 'pointer', action: 'up', button, ...lastPoint });
  keys.clear();
  buttons.clear();
  lastPoint = null;
}

function close(s, message) {
  if (!s || s !== current) return;
  releaseInput();
  current = null;
  clearTimeout(s.timer);
  s.send.cancelPending();
  s.pc.close();
  if (document.fullscreenElement) document.exitFullscreen().catch(() => {});
  releaseLease(s.lease);
  video.srcObject = null;
  $('composer').reset();
  $('composer').hidden = $('stage').hidden = true;
  $('login').hidden = $('join').disabled = false;
  $('status').textContent = message;
  $('code').focus();
}

$('login').onsubmit = async e => {
  e.preventDefault();
  if (current || !/^[A-Za-z0-9_-]{1,48}$/.test(app)) return;
  if (!window.RTCPeerConnection) {
    $('status').textContent = '浏览器不支持 WebRTC。';
    return;
  }
  const pc = new RTCPeerConnection({ iceServers: [] });
  const channel = pc.createDataChannel('input');
  const mouse = pc.createDataChannel('mouse', { ordered: false, maxRetransmits: 0 });
  const s = current = { pc, channel, send: inputSender(channel, mouse), ready: false };
  $('join').disabled = true;
  $('status').textContent = '正在验证并连接…';
  s.timer = setTimeout(() => close(s, '连接超时，请检查窗口和网络。'), 20000);
  // 画面和控制通道都就绪后才接受输入，避免黑屏时误操作。
  const show = () => {
    if (s !== current || s.ready || channel.readyState !== 'open' || !video.videoWidth || video.readyState < 2) return;
    clearTimeout(s.timer);
    $('login').hidden = true;
    $('stage').hidden = false;
    s.ready = true;
    video.focus();
  };
  channel.onopen = video.onloadeddata = show;
  channel.onclose = () => close(s, '控制通道已断开。');
  pc.ontrack = ({ track }) => {
    if (s !== current || track.kind !== 'video') return;
    video.srcObject = new MediaStream([track]);
    video.play().catch(() => close(s, '无法播放远程画面。'));
  };
  pc.onconnectionstatechange = () => {
    if (['disconnected', 'failed', 'closed'].includes(pc.connectionState)) close(s, '连接已结束。');
  };
  try {
    pc.addTransceiver('video', { direction: 'recvonly' });
    await pc.setLocalDescription(await pc.createOffer());
    if (s !== current) return;
    const body = JSON.stringify({ code: $('code').value, sdp: pc.localDescription.sdp });
    $('code').value = '';
    const res = await fetch(`/app/${app}/offer`, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body });
    const errors = {
      403: '应用名或授权码错误。',
      409: '该应用已有控制者。',
      410: '窗口不可用，请检查是否已关闭或最小化。',
      423: '主机已锁屏，请在主机解锁后重试。',
      429: '尝试过于频繁，请稍后重试。',
    };
    if (!res.ok) return close(s, errors[res.status] || '协商失败，请检查 H.264 支持。');
    const result = await res.json();
    if (s !== current) return releaseLease(result.lease);
    s.lease = result.lease;
    await pc.setRemoteDescription({ type: 'answer', sdp: result.sdp });
  } catch { close(s, '连接失败，请检查网络或浏览器支持。'); }
};

// 按实际视频宽高排除留黑；拖出边界仍要向原控件发送释放事件。
function position(e) {
  const rect = video.getBoundingClientRect();
  if (!video.videoWidth || !rect.width || !rect.height) return null;
  const scale = Math.min(rect.width / video.videoWidth, rect.height / video.videoHeight);
  const x = (e.clientX - rect.left - rect.width / 2) / (video.videoWidth * scale) + .5;
  const y = (e.clientY - rect.top - rect.height / 2) / (video.videoHeight * scale) + .5;
  if (!buttons.size && (x < 0 || x > 1 || y < 0 || y > 1)) return null;
  return { x: Math.max(0, Math.min(1, x)), y: Math.max(0, Math.min(1, y)) };
}

for (const action of ['down','move','up']) {
  video.addEventListener(`pointer${action}`, e => {
    if (!e.isPrimary || !current?.ready) return;
    const p = position(e);
    if (!p) return;
    e.preventDefault();
    // 鼠标多键组合时其余按钮的变化会通过 pointermove 上报。
    const mask = [1,4,2,8,16][e.button];
    const held = !!(mask && (e.buttons & mask));
    const changed = e.pointerType === 'mouse' && action === 'move' && mask && held !== buttons.has(e.button);
    const next = changed ? (held ? 'down' : 'up') : action;
    if (next === 'down') {
      video.focus();
      video.setPointerCapture(e.pointerId);
      buttons.add(e.button);
    } else if (next === 'up' && !buttons.delete(e.button)) return;
    lastPoint = p;
    send({ type: 'pointer', action: next, button: e.button, buttons: e.buttons, ...p });
  });
}
video.onpointercancel = video.onblur = releaseInput;
video.onlostpointercapture = () => { if (buttons.size) releaseInput(); };
video.oncontextmenu = e => e.preventDefault();
video.onwheel = e => {
  e.preventDefault();
  const p = position(e);
  if (p) send({type:'wheel', ...p, pixel:true, dx:e.deltaX, dy:e.deltaY * (e.deltaMode ? 16 : 1)});
};
video.onkeydown = e => {
  if (e.metaKey || e.altKey || e.isComposing) return;
  e.preventDefault();
  // 普通应用发送已解析字符，游戏保留物理键按下与抬起的时间间隔。
  if ($('mode').value === 'app' && e.key.length === 1 && !e.ctrlKey) {
    send({ type: 'text', text: e.key });
    return;
  }
  keys.add(e.code);
  send({ type: 'key', action: 'down', code: e.code, repeat: e.repeat });
};
video.onkeyup = e => {
  if (keys.delete(e.code)) send({ type: 'key', action: 'up', code: e.code });
};
$('mode').onchange = () => { releaseInput(); video.focus(); };
$('write').onclick = () => { $('composer').hidden = false; $('composer').elements[0].focus(); };
$('cancel').onclick = () => { $('composer').reset(); $('composer').hidden = true; video.focus(); };
$('composer').onsubmit = e => {
  e.preventDefault();
  send({ type: 'text', text: $('composer').elements[0].value });
  $('cancel').click();
};
$('quit').onclick = () => close(current, '已断开连接。');
$('full').onclick = () => {
  if (document.fullscreenElement) document.exitFullscreen();
  else $('stage').requestFullscreen?.();
  video.focus();
};
window.addEventListener('blur', releaseInput);
window.addEventListener('pagehide', () => close(current, '已断开连接。'));
