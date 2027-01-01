import { setViewerOffer } from './codec.js';
import { inputSender } from './input-sender.js';
import { createPresentationWatchdog } from './presentation-watchdog.js';

const $ = id => document.getElementById(id);
const video = $('screen');
const presentation = $('presentation');
const touchViewer = navigator.userAgentData?.mobile === true ||
  (navigator.maxTouchPoints > 0 && (matchMedia('(pointer: coarse)').matches || matchMedia('(hover: none)').matches));
const app = location.pathname.split('/').pop();
$('app').textContent = $('name').textContent = app;
let current = null;
let modeChosen = false;
const keys = new Set();
// 保存物理按钮而非映射后的按钮，左右键同时按住时也能正确配对松手。
const buttons = new Set();
// 只在游戏点选时保存本次触点；进入拖动、松手或取消后立即作废。
let touchAnchor = null;
const rightMode = $('rightMode');

// 只改变本次连接的远程指针，切换前结束旧手势，不修改本地鼠标或其他页面的状态。
rightMode.onclick = () => {
  if (!current?.ready) return;
  releaseInput();
  current.rightClick = !current.rightClick;
  rightMode.setAttribute('aria-checked', String(current.rightClick));
  video.focus();
};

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
  // 取消与真实松手不同：不能在失焦时选中尚未确认的游戏列表项。
  if ((keys.size || buttons.size) && current?.channel.readyState === 'open') {
    current.send.cancelPending();
    current.channel.send('cancel-window-input');
  }
  keys.clear();
  buttons.clear();
  touchAnchor = null;
}

// 仅为主机确认的游戏窗口提供列表和直控选项。模式只改变游戏按键时序，不改变授权范围。
function syncGameMode(s) {
  if (s?.ready && s.gamePointer && s.channel.readyState === 'open') {
    const mode = $('mode').value;
    s.channel.send(mode === 'list' ? 'game-list' : mode === 'direct' ? 'game-direct' : 'game-tap');
  }
}

function close(s, message) {
  if (!s || s !== current) return;
  releaseInput();
  rightMode.setAttribute('aria-checked', 'false');
  s.point?.remove();
  current = null;
  clearTimeout(s.timer);
  s.watchdog?.stop();
  cancelAnimationFrame(s.paint);
  presentation.hidden = $('resume').hidden = true;
  presentation.width = presentation.height = 0;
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

// 触屏端的模拟器画面通过独立画布提交，避免系统视频合成层只显示首帧。
// 仍由同一条 WebRTC 轨道解码。按显示时钟限速，不读取像素、不保存画面，不改变命中区域。
function paintMobileGame(s) {
  const ctx = presentation.getContext('2d', { alpha: false });
  if (!ctx) return;
  let last = -Infinity;
  function paint(now) {
    if (current !== s) return;
    if (now - last >= 31 && document.visibilityState === 'visible' && !video.paused &&
        video.readyState >= 2 && video.videoWidth && video.videoHeight) {
      if (presentation.width !== video.videoWidth || presentation.height !== video.videoHeight) {
        presentation.width = video.videoWidth;
        presentation.height = video.videoHeight;
      }
      try {
        ctx.drawImage(video, 0, 0);
        presentation.hidden = false;
        last = now;
      } catch {
        // 设备不支持直接绘制流媒体时立即露出原生视频，不能保留上一张静止画面。
        presentation.hidden = true;
        return;
      }
    }
    s.paint = requestAnimationFrame(paint);
  }
  s.paint = requestAnimationFrame(paint);
}

// 部分手机要求在播放器可见后或由手势触发播放。异步回调不得修改后续连接。
function playStream(s) {
  if (current !== s || !video.srcObject) return;
  video.play().catch(error => {
    if (current !== s || !video.paused || error.name === 'AbortError') return;
    if (error.name !== 'NotAllowedError') return close(s, '无法播放远程画面。');
    $('stage').hidden = $('resume').hidden = false;
  });
}

// 浏览器恢复前台后，分别处理播放器暂停、网络解码停滞和主机采集停止三种情况。
function refreshVideo(s, reopen = false) {
  if (!s || current !== s || !s.ready) return;
  if (video.srcObject && video.paused) playStream(s);
  if (s.channel.readyState !== 'open') return;
  if (reopen) s.channel.send('refresh-window');
  s.channel.send('request-keyframe');
}

function monitorPlayback(s) {
  let previous = null;
  let stalled = 0;
  s.watchdog = createPresentationWatchdog({
    video,
    isSessionActive: () => current === s && s.ready,
    checkIntervalMs: 2000,
    minDecodedDelta: 2,
    readDiag: async () => {
      const stats = await s.pc.getStats().catch(() => null);
      if (!stats || current !== s) return null;
      let inbound;
      stats.forEach(row => {
        if (row.type === 'inbound-rtp' && row.kind === 'video') inbound = row;
      });
      if (typeof inbound?.framesDecoded !== 'number') return null;
      const count = inbound.framesDecoded;
      stalled = count === previous ? stalled + 1 : 0;
      previous = count;
      // 发送端静态时也会定期重发。如果连解码计数都不动，先请求关键帧，再恢复采集。
      if (stalled === 1 || stalled === 3) refreshVideo(s, stalled === 3);
      return inbound;
    },
    onResumeVideo: () => refreshVideo(s),
    onRequestKeyframe: () => refreshVideo(s),
    onReconnect: () => close(s, '视频显示未能恢复，请重新连接。'),
  });
  s.watchdog.start();
}

$('resume').onclick = () => {
  if (!current) return;
  playStream(current);
  video.focus();
};
$('refresh').onclick = () => {
  refreshVideo(current, true);
  video.focus();
};
video.onpause = () => {
  current?.watchdog?.onPause();
  if (document.visibilityState === 'visible' && video.srcObject) refreshVideo(current);
};
video.onplaying = () => {
  $('resume').hidden = true;
  current?.watchdog?.onPlaying();
};
document.addEventListener('visibilitychange', () => {
  if (document.visibilityState !== 'visible') return releaseInput();
  const s = current;
  if (!s?.ready) return;
  s.watchdog?.reset();
  if (s.mobileGame && s.stream) {
    // 从后台恢复时重挂原视频轨道，不创建第二个控制会话。
    presentation.hidden = true;
    video.srcObject = null;
    video.srcObject = s.stream;
    playStream(s);
  }
  refreshVideo(s);
});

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
  const s = current = { pc, channel, send: inputSender(channel, mouse), ready: false, rightClick: false };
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
    syncGameMode(s);
    monitorPlayback(s);
    if (s.mobileGame) paintMobileGame(s);
    if (video.paused) playStream(s);
    video.focus();
  };
  // 回执只属于发送输入的当前连接，不能显示上一个共享应用的落点。
  channel.addEventListener('message', ({ data }) => {
    if (s !== current || !s.ready || !s.gamePointer || typeof data !== 'string') return;
    const point = /^game-point (\d{1,5}) (\d{1,5})$/.exec(data);
    if (point && +point[1] <= 65535 && +point[2] <= 65535) showGamePoint(s, +point[1], +point[2]);
  });
  channel.onopen = video.onloadeddata = video.oncanplay = show;
  channel.onclose = () => close(s, '控制通道已断开。');
  pc.ontrack = ({ track }) => {
    if (s !== current || track.kind !== 'video') return;
    s.stream = new MediaStream([track]);
    video.muted = video.playsInline = true;
    video.srcObject = s.stream;
    playStream(s);
  };
  pc.onconnectionstatechange = () => {
    if (['disconnected', 'failed', 'closed'].includes(pc.connectionState)) close(s, '连接已结束。');
  };
  try {
    pc.addTransceiver('video', { direction: 'recvonly' });
    // 默认 H.264 等级可能只够 720p30。复用解码能力探测，只有浏览器支持且播放流畅
    // 才协商高清等级。授权前不查询窗口尺寸，主机按真实窗口大小和最终协商上限编码。
    await setViewerOffer(pc, { pixelWidth: 1920, pixelHeight: 1080 }, touchViewer ? 30 : 60, 'H264', false, 30);
    if (s !== current) return;
    const body = JSON.stringify({ touchViewer, code: $('code').value, sdp: pc.localDescription.sdp });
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
    s.mobileGame = result.mobileGame === true;
    s.gamePointer = result.gamePointer === true || result.hostedGame === true;
    const mode = $('mode');
    mode.querySelector('[value="game"]').textContent = s.gamePointer ? '游戏点选' : '游戏按键';
    for (const [value, label] of [['list', '列表定点'], ['direct', '游戏直控']]) {
      const option = mode.querySelector(`[value="${value}"]`);
      if (s.gamePointer && !option) mode.add(new Option(label, value));
      if (!s.gamePointer && option) {
        if (mode.value === value) modeChosen = false;
        option.remove();
      }
    }
    if (!modeChosen) mode.value = result.gameKeys ? 'game' : 'app';
    await pc.setRemoteDescription({ type: 'answer', sdp: result.sdp });
  } catch { close(s, '连接失败，请检查网络或浏览器支持。'); }
};

// 触屏可能显示独立画布，点击和落点回执必须按当前可见图层的内容矩形换算，不能混用底层视频尺寸。
function pictureBounds() {
  const canvas = !presentation.hidden;
  const rect = (canvas ? presentation : video).getBoundingClientRect();
  const w = canvas ? presentation.width : video.videoWidth;
  const h = canvas ? presentation.height : video.videoHeight;
  if (!w || !h || !rect.width || !rect.height) return null;
  const scale = Math.min(rect.width / w, rect.height / h);
  const width = w * scale, height = h * scale;
  return { left: rect.left + (rect.width - width) / 2, top: rect.top + (rect.height - height) / 2, width, height };
}

// 显示主机已投递的位置，不复用浏览器点击位置。回执不代表游戏执行结果，不截获后续手势。
function showGamePoint(s, x, y) {
  const box = pictureBounds();
  if (!box || document.hidden) return;
  const stage = $('stage').getBoundingClientRect();
  s.point?.remove();
  const point = s.point = document.createElement('span');
  point.className = 'game-point';
  point.setAttribute('aria-hidden', 'true');
  point.style.left = `${box.left - stage.left + x / 65535 * box.width}px`;
  point.style.top = `${box.top - stage.top + y / 65535 * box.height}px`;
  point.onanimationend = () => point.remove();
  $('stage').append(point);
}

// 排除画面外的留黑；拖出边界仍要向原控件发送释放事件。
function position(e) {
  const rect = pictureBounds();
  if (!rect) return null;
  const x = (e.clientX - rect.left) / rect.width;
  const y = (e.clientY - rect.top) / rect.height;
  if (!buttons.size && (x < 0 || x > 1 || y < 0 || y > 1)) return null;
  return { x: Math.max(0, Math.min(1, x)), y: Math.max(0, Math.min(1, y)) };
}

for (const action of ['down','move','up']) {
  video.addEventListener(`pointer${action}`, e => {
    if (!e.isPrimary || !current?.ready) return;
    let p = position(e);
    if (!p) return;
    e.preventDefault();
    // 手机缩小工作台后，手指轻微漂移就可能跨过主机的游戏像素阈值，误触发拖动。
    // 在屏幕上先过滤 4 个 CSS 像素以内的抖动；一旦拖出范围，即使回来也不再吸附。
    if (action === 'down') {
      const tap = current.gamePointer && e.pointerType === 'touch' && ['game', 'list'].includes($('mode').value);
      touchAnchor = tap ? { id: e.pointerId, x: e.clientX, y: e.clientY, point: p } : null;
    } else if (touchAnchor?.id === e.pointerId) {
      if (Math.hypot(e.clientX - touchAnchor.x, e.clientY - touchAnchor.y) <= 4) {
        if (action === 'move') return;
        p = touchAnchor.point;
      }
      touchAnchor = null;
    }
    // 鼠标多键组合时其余按钮的变化会通过 pointermove 上报。
    const mask = [1,4,2,8,16][e.button];
    const held = !!(mask && (e.buttons & mask));
    const changed = e.pointerType === 'mouse' && action === 'move' && mask && held !== buttons.has(e.button);
    const next = changed ? (held ? 'down' : 'up') : action;
    if (next === 'down') {
      video.focus();
      // 触摸屏通常已经隐式捕获指针，不能让不支持显式捕获的内核阻断按下指令。
      try { video.setPointerCapture(e.pointerId); } catch {}
      buttons.add(e.button);
    } else if (next === 'up' && !buttons.delete(e.button)) return;
    // 轻触和鼠标左键都用按钮 0。将按下、拖动和松手统一映射到右键 2，其余键照常传递。
    let button = e.button, pressed = e.buttons;
    if (current.rightClick) {
      if (next !== 'move' && (button === 0 || button === 2)) {
        // 左右键共享一个远程右键，只发送第一次按下和最后一次松开。
        if (buttons.has(button === 0 ? 2 : 0)) return;
        button = 2;
      }
      if (pressed & 1) pressed = (pressed & ~1) | 2;
    }
    send({ type: 'pointer', action: next, button, buttons: pressed, ...p });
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
$('mode').onchange = () => { modeChosen = true; releaseInput(); syncGameMode(current); video.focus(); };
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
