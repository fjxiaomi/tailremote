import { createOwnerDevice } from './owner-device.js';
import { setViewerOffer } from './codec.js';
import { findSelectedCandidatePair } from './rtc-stats.js';
import { inputSender } from './input-sender.js';
import { createPresentationWatchdog } from './presentation-watchdog.js';

const $ = id => document.getElementById(id);
const video = $('screen');
const presentation = $('presentation');
const touchViewer = navigator.userAgentData?.mobile === true ||
  (navigator.maxTouchPoints > 0 && (matchMedia('(pointer: coarse)').matches || matchMedia('(hover: none)').matches));
const app = location.pathname.split('/').pop();
const takeover = $('takeover');
$('app').textContent = $('name').textContent = $('takeoverApp').textContent = app;
let current = null;
const device = createOwnerDevice({ $, app, active: () => current, release: releaseInput });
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
  if (s?.ready && !s.restoring && !device.open && s.channel.readyState === 'open') s.send(event);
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

// 只切换本页的状态栏，不改变浏览器全屏状态。收起输入框时保留草稿，断开连接时再清空。
function setPageFull(active) {
  $('toolbar').hidden = active;
  $('showToolbar').hidden = !active;
  if (active) $('composer').hidden = true;
}

// 新画面就绪前不发送操作，也不保留先前手势。登录页与已连接的视频页都需要反馈。
function restoring(s, active) {
  if (s !== current) return;
  releaseInput();
  s.send.cancelPending();
  s.restoring = active;
  $('windowRestore').hidden = !active;
  if (!s.ready) $('status').textContent = active ? '正在还原应用，等待新画面…' : '正在等待应用画面…';
}

// 只显示 Apps 已核对的会话状态，不跳转到其他程序，不将应用授权码当作系统凭据。
function showRecovery(s, message) {
  if (s !== current) return;
  close(s, message);
  $('code').value = '';
  $('login').hidden = true;
  $('recoveryApp').textContent = app;
  $('recoveryReason').textContent = message;
  $('recoveryService').textContent = s.rdpDisconnected || s.sessionState === 'disconnected'
    ? '原 Windows 远程桌面已断开。请由机主恢复原登录会话，不要注销。'
    : s.locked || s.sessionState === 'locked' ? 'Windows 已锁屏。请机主解锁原会话后，在本页重新连接应用。'
    : '请机主核对原 Windows 会话和应用是否可用，再在本页重新连接。';
  $('recovery').hidden = false;
  device.showRecovery(s.deviceNonce);
  $('retryApp').focus();
}

// 重新连接只回到原应用的授权表单，不自动重试，也不保存先前输入。
$('retryApp').onclick = $('cancelRecovery').onclick = () => {
  device.resetRecovery();
  $('recovery').hidden = true;
  $('login').hidden = false;
  $('status').textContent = '';
  $('code').focus();
};

// 状态栏数字始终表示手机实际解码速度；展开后才显示主机测量值，不用目标帧率填充。
function updateRates(s) {
  if (!s?.rates) { $('rateDetail').textContent = '正在采样主机帧率…'; return; }
  const {source, capture, encoded} = s.rates;
  $('rateDetail').textContent = `${source} · 采集 ${capture} · 编码 ${encoded} · 解码 ${$('fps').textContent} FPS`;
}
$('fpsToggle').onclick = () => {
  $('rateDetail').hidden = !$('rateDetail').hidden;
  $('fpsToggle').setAttribute('aria-expanded', String(!$('rateDetail').hidden));
  updateRates(current);
  video.focus();
};

function close(s, message) {
  if (!s || s !== current) return;
  releaseInput();
  rightMode.setAttribute('aria-checked', 'false');
  s.point?.remove();
  device.close();
  current = null;
  if (takeover.open) takeover.close('cancel');
  clearTimeout(s.timer);
  clearInterval(s.statsTimer);
  $('rateDetail').hidden = true;
  $('fpsToggle').setAttribute('aria-expanded', 'false');
  s.watchdog?.stop();
  $('fps').textContent = $('speed').textContent = $('traffic').textContent = '—';
  cancelAnimationFrame(s.paint);
  $('windowRestore').hidden = presentation.hidden = $('resume').hidden = true;
  presentation.width = presentation.height = 0;
  s.send.cancelPending();
  s.pc.close();
  if (document.fullscreenElement) document.exitFullscreen().catch(() => {});
  releaseLease(s.lease);
  video.srcObject = null;
  $('composer').reset();
  $('composer').hidden = $('stage').hidden = true;
  setPageFull(false);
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

// 网速与流量都按十进制字节显示，保留小流量的精度，避免大数字挤占工具栏。
function formatBytes(bytes) {
  const units = ['B', 'KB', 'MB', 'GB', 'TB'];
  let unit = 0;
  while (bytes >= 1000 && unit < units.length - 1) {
    bytes /= 1000;
    unit++;
  }
  const digits = unit === 0 || bytes >= 100 ? 0 : bytes >= 10 ? 1 : 2;
  return `${bytes.toFixed(digits)} ${units[unit]}`;
}

// 单窗口只有一路视频。传输层已包含控制消息，不能把不同层的字节数相加。
function updateStats(stats, last) {
  let inbound, transport;
  let inputBytes = 0;
  for (const row of stats.values()) {
    if (row.type === 'inbound-rtp' && (row.kind === 'video' || row.mediaType === 'video')) inbound = row;
    if (row.type === 'transport' && row.bytesReceived > 0) transport = row;
    if (row.type === 'data-channel') inputBytes += (row.bytesSent || 0) + (row.bytesReceived || 0);
  }
  if (!inbound) return null;
  // 部分浏览器只提供候选对或媒体层计数，后者用视频和数据通道估算本次用量。
  const network = transport || findSelectedCandidatePair(stats);
  const source = network?.bytesReceived > 0 ? network : inbound;
  const received = source.bytesReceived;
  const bytes = source === inbound
    ? received + (inbound.headerBytesReceived || 0) + inputBytes
    : received + (source.bytesSent || 0);
  const at = performance.now();
  const seconds = last && (at - last.at) / 1000;
  const sameSource = source.id === last?.sourceId && source.type === last?.type;
  // 切回前台或计数器重置后重新建立速率基线，不把后台间隔算作实时网速。
  const recent = seconds > 0 && seconds < 3;
  const speed = recent && sameSource && received >= last.received ? (received - last.received) / seconds : null;
  // 不统计画布的重复绘制。缺少解码统计时才使用播放器的累计帧数。
  let fps = inbound.framesPerSecond;
  const frames = inbound.framesDecoded ?? video.getVideoPlaybackQuality?.().totalVideoFrames;
  if (recent && inbound.id === last.inbound.id && frames >= last.frames &&
      (Number.isFinite(inbound.framesDecoded) || !Number.isFinite(fps))) {
    fps = (frames - last.frames) / seconds;
  }
  // 同一层切换连接路径或计数器回绕时保留此前用量；跨层回退时两者覆盖同一段会话。
  let total = bytes;
  if (last && Number.isFinite(last.total)) {
    total = last.type === source.type
      ? last.total + (sameSource && bytes >= last.bytes ? bytes - last.bytes : bytes)
      : Math.max(last.total, bytes);
  }
  $('fps').textContent = Number.isFinite(fps) ? Math.round(fps) : '—';
  if (!$('rateDetail').hidden) updateRates(current);
  $('speed').textContent = Number.isFinite(speed) ? `${formatBytes(speed)}/s` : '—';
  $('traffic').textContent = Number.isFinite(total) ? formatBytes(total) : '—';
  return { at, inbound, frames, type: source.type, sourceId: source.id, received, bytes, total };
}

// 每秒采样一次。播放检测仍按原来的两秒周期运行，两者共用同一份报告和正在等待的请求。
function monitorPlayback(s) {
  let previousDecoded = null;
  let stalled = 0;
  let last = null;
  let pending = null;
  function sample() {
    if (current !== s || document.hidden) return null;
    if (pending) return pending;
    if (last && performance.now() - last.at < 500) return last.inbound;
    pending = s.pc.getStats().then(stats => {
      // 断开后旧连接的异步结果不能覆盖新连接的读数。
      if (current !== s) return null;
      const next = updateStats(stats, last);
      if (next) last = next;
      return next?.inbound;
    }).catch(() => null).finally(() => { pending = null; });
    return pending;
  }
  sample();
  s.statsTimer = setInterval(sample, 1000);
  s.watchdog = createPresentationWatchdog({
    video,
    isSessionActive: () => current === s && s.ready,
    checkIntervalMs: 2000,
    minDecodedDelta: 2,
    readDiag: async () => {
      const inbound = await sample();
      if (current !== s || typeof inbound?.framesDecoded !== 'number') return null;
      const count = inbound.framesDecoded;
      stalled = count === previousDecoded ? stalled + 1 : 0;
      previousDecoded = count;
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

// 只接受本次弹窗的明确确认。按 Esc 或页面离开都视为取消，不沿用上一次的选择。
async function confirmTakeover(changed) {
  const message = changed ? '等待确认期间，控制者已更换。继续接管将断开现在的连接。'
    : '另一个连接正在控制此应用。接管后，原连接将断开，改由此页面控制。';
  if (!takeover.showModal) return window.confirm(`是否接管 ${app}？\n${message}`);
  $('takeoverMessage').textContent = message;
  takeover.returnValue = 'cancel';
  takeover.showModal();
  await new Promise(resolve => takeover.addEventListener('close', resolve, { once: true }));
  return takeover.returnValue === 'confirm';
}

// 按主机返回的剩余时间提示。只解禁提交按钮，不缓存授权码、不自动重发请求。
function waitToRetry(s, response, busy) {
  if (s !== current) return;
  const delay = Number(response.headers.get('Retry-After'));
  const known = Number.isInteger(delay) && delay >= 1 && delay <= 60;
  const seconds = known ? delay : busy ? 2 : 60;
  const reason = busy ? (s.sessionState === 'disconnected' ? 'RDP 已断开，应用主机正忙。' : '应用主机正忙。')
    : known ? '此应用的授权码校验失败次数过多。' : '主机正忙或授权码尝试次数过多。';
  close(s, '');
  const end = Date.now() + seconds * 1000;
  const tick = () => {
    if (current) return;
    const left = Math.max(0, Math.ceil((end - Date.now()) / 1000));
    $('join').disabled = left > 0;
    $('status').textContent = left ? `${reason}请在 ${left} 秒后手动重试。` : '可以重新输入应用授权码了。';
    if (left) setTimeout(tick, 1000);
  };
  tick();
}

$('login').onsubmit = async e => {
  e.preventDefault();
  if (current || $('join').disabled || !/^[A-Za-z0-9_-]{1,48}$/.test(app)) return;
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
  const noLockedFrame = '锁屏后未收到应用画面，请在主机解锁后重试。';
  const noRdpFrame = 'RDP-01：断开后未收到视频。请重新连接原远程桌面，再连接此应用。';
  // 只识别固定的采集阶段，不直接显示网络端发来的任意文本。
  const paintErrors = new Map([
    ['app-rdp-wgc', 'RDP-03：Windows 窗口采集没有返回画面。'],
    ['app-rdp-empty', 'RDP-04：应用未返回有效的离屏画面。'],
    ['app-rdp-game-empty', 'RDP-05：工作台有画面，但托管游戏没有返回有效画面。'],
    ['app-rdp-rejected', 'RDP-06：窗口权限、可见性或位置校验未通过。'],
    ['app-rdp-busy', 'RDP-07：等待应用绘制超时。'],
  ]);
  // 已出画后也可能只是网络中断，不要把所有断线都误报成远程桌面停止渲染。
  const connectionError = fallback => {
    if (s.restoring) return '未能还原应用，请在主机检查窗口状态。';
    if (s.paintError) return s.paintError;
    if (s.ready) return fallback;
    if (s.rdpDisconnected) return noRdpFrame;
    return s.locked ? noLockedFrame : fallback;
  };
  const endConnection = fallback => {
    const message = connectionError(fallback);
    if (s.paintError || s.rdpDisconnected || s.locked) showRecovery(s, message);
    else close(s, message);
  };
  const startTimeout = () => setTimeout(() => endConnection('连接超时，请检查窗口和网络。'), 20000);
  s.timer = startTimeout();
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
  channel.onmessage = ({ data }) => {
    if (s !== current) return;
    if (typeof data === 'string' && data.startsWith('app-video-stats ')) {
      const match = /^app-video-stats (wgc|paint|full|unknown) (\d{1,3}) (\d{1,3})$/.exec(data);
      if (!match) return;
      const label = {wgc:'WGC', paint:'快速离屏', full:'兼容离屏', unknown:'窗口采集'};
      s.rates = {source:label[match[1]], capture:match[2], encoded:match[3]};
      if (!$('rateDetail').hidden) updateRates(s);
      return;
    }
    if (typeof data === 'string' && data.startsWith('app-device:')) return device.receive(s, data);
    if (data === 'app-restoring' || data === 'app-restored') return restoring(s, data === 'app-restoring');
    if (data === 'app-desktop-unavailable') return showRecovery(s, '主机会话已断开、锁屏或暂时不可用。');
    if (data === 'app-restore-failed') return close(s, '无法还原应用或获取新画面，请在主机检查窗口。');
    if (data === 'app-locked' || data === 'app-unlocked' || data === 'app-rdp-disconnected') {
      if (s.restoring) restoring(s, false);
      // 主机已取消旧手势并等待新帧，浏览器也要清理旧按键和待发移动。
      s.paintError = null;
      s.rates = null;
      updateRates(s);
      s.sessionState = null;
      if (data === 'app-unlocked') s.deviceNonce = null;
      s.locked = data === 'app-locked';
      s.rdpDisconnected = data === 'app-rdp-disconnected';
      releaseInput();
      s.send.cancelPending();
      return;
    }
    if (paintErrors.has(data)) {
      s.paintError = paintErrors.get(data) + ' 请重新连接原远程桌面。';
      if (!s.ready) $('status').textContent = '正在重试…' + paintErrors.get(data);
      releaseInput();
      s.send.cancelPending();
      return;
    }
    if (data === 'app-rdp-resumed') { s.paintError = null; return; }
    if (data === 'app-rdp-no-frame') return showRecovery(s, s.paintError || noRdpFrame);
    if (data === 'app-lock-no-frame') return showRecovery(s, noLockedFrame);
    if (data !== 'app-taken-over') return;
    // 主机已撤销原租约，无需再请求断开。
    s.lease = null;
    close(s, '此应用已由其他连接接管。');
  };
  channel.onclose = () => endConnection('控制通道已断开。');
  pc.ontrack = ({ track }) => {
    if (s !== current || track.kind !== 'video') return;
    s.stream = new MediaStream([track]);
    video.muted = video.playsInline = true;
    video.srcObject = s.stream;
    playStream(s);
  };
  pc.onconnectionstatechange = () => {
    if (['disconnected', 'failed', 'closed'].includes(pc.connectionState)) endConnection('连接已结束。');
  };
  try {
    pc.addTransceiver('video', { direction: 'recvonly' });
    // 默认 H.264 等级可能只够 720p30。复用解码能力探测，只有浏览器支持且播放流畅
    // 才协商高清等级。授权前不查询窗口尺寸，主机按真实窗口大小和最终协商上限编码。
    await setViewerOffer(pc, { pixelWidth: 1920, pixelHeight: 1080 }, touchViewer ? 30 : 60, 'H264', false, 30);
    if (s !== current) return;
    const body = JSON.stringify({ touchViewer, code: $('code').value, sdp: pc.localDescription.sdp });
    $('code').value = '';
    const headers = { 'Content-Type': 'application/json' };
    const postOffer = () => fetch(`/app/${app}/offer`, { method: 'POST', headers, body });
    let res = await postOffer();
    while (s === current && res.status === 409) {
      const token = res.headers.get('X-App-Takeover');
      if (!token) break;
      // 等待用户决定不计入连接超时。复用原协商和授权码，控制者变化时须重新确认。
      clearTimeout(s.timer);
      $('status').textContent = '正在等待接管确认…';
      const confirmed = await confirmTakeover(!!headers['X-App-Takeover']);
      if (s !== current) return;
      if (!confirmed) return close(s, '已取消接管。');
      $('status').textContent = '正在接管应用…';
      s.timer = startTimeout();
      headers['X-App-Takeover'] = token;
      res = await postOffer();
    }
    const errors = {
      403: '应用名或授权码错误。',
      409: '该应用已有控制者。',
      410: '窗口不可用，请检查是否已隐藏、关闭或更换。',
      423: '未授权当前状态或主机会话不可用。请解锁或重新连接原远程桌面。',
    };
    s.sessionState = res.headers.get('X-App-Recovery');
    s.deviceNonce = res.headers.get('X-App-Device-Check');
    if (res.status === 429) return waitToRetry(s, res, false);
    if (res.status === 503 && res.headers.get('X-App-Window-State') === 'busy') return waitToRetry(s, res, true);
    if (res.status === 423) return showRecovery(s, errors[423]);
    if (res.status === 503 && res.headers.get('X-App-Window-State') === 'rdp-no-frame')
      return showRecovery(s, 'RDP-02：无法获取授权窗口或尺寸。请还原窗口并检查工作台和游戏是否仍在运行。');
    if (!res.ok) return close(s, errors[res.status] || '协商失败，请检查 H.264 支持。');
    const result = await res.json();
    if (s !== current) return releaseLease(result.lease);
    s.lease = result.lease;
    s.locked = result.locked === true;
    s.rdpDisconnected = result.rdpDisconnected === true;
    if (s.rdpDisconnected) $('status').textContent = '正在等待远程桌面断开后的应用画面…';
    else if (s.locked) $('status').textContent = '正在等待锁屏中的应用画面…';
    else if (result.minimized) $('status').textContent = '正在连接，连接后将还原应用…';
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
    if (device.open || !e.isPrimary || !current?.ready || current.restoring) return;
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
  if (device.open || e.metaKey || e.altKey || e.isComposing || current?.restoring) return;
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
$('pageFull').onclick = () => { setPageFull(true); video.focus(); };
$('showToolbar').onclick = () => { setPageFull(false); video.focus(); };
$('full').onclick = () => {
  if (document.fullscreenElement) document.exitFullscreen();
  else $('stage').requestFullscreen?.();
  video.focus();
};
window.addEventListener('blur', releaseInput);
window.addEventListener('pagehide', () => {
  device.resetRecovery();
  close(current, '已断开连接。');
});
