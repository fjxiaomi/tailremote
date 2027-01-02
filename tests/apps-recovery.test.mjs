import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { runInNewContext } from 'node:vm';
import { createOwnerDevice } from '../windows/apps/viewer/owner-device.js';

// 只运行本地控制端的事件处理逻辑，DOM、RTC、计时器与请求均为内存替身，不启动浏览器。
const source = readFileSync(new URL('../windows/apps/viewer/viewer.js', import.meta.url), 'utf8')
  .replace(/^import .*;\r?$/gm, '');
const markup = readFileSync(new URL('../windows/apps/viewer/index.html', import.meta.url), 'utf8');

function viewer(status, sessionState = 'unknown', headers = {}) {
  let clock = 1000;
  const timers = new Map();
  const controls = {}, requests = [], channels = [], inputs = [];
  const noop = () => {};
  for (const [, id] of markup.matchAll(/\bid="([^"]+)"/g)) {
    controls[id] = { hidden: id !== 'login', textContent: '', value: '', addEventListener: noop, reset: noop,
      setAttribute: noop, focus: noop, querySelector: selector => selector === '[value="game"]' ? {} : null };
  }
  class Peer {
    localDescription = {sdp: 'local'};
    createDataChannel() {
      const ch = {addEventListener: noop, send: noop, readyState: 'open'};
      channels.push(ch);
      return ch;
    }
    async getStats() { return new Map(); }
    addTransceiver() {}
    setRemoteDescription() {}
    close() {}
  }
  const env = {
    window: {RTCPeerConnection: Peer, addEventListener: noop}, RTCPeerConnection: Peer,
    document: {getElementById: id => controls[id], addEventListener: noop},
    navigator: {maxTouchPoints: 0}, location: {pathname: '/app/test'},
    Date: {now:() => clock},
    setTimeout: (callback, ms) => { timers.set(callback, clock + ms); return callback; },
    clearTimeout: callback => timers.delete(callback), setInterval: noop, clearInterval: noop, cancelAnimationFrame: noop,
    createOwnerDevice, setViewerOffer: noop, createPresentationWatchdog: () => ({start:noop,stop:noop}),
    inputSender: () => Object.assign(x => inputs.push(x), { cancelPending: noop }),
    fetch: async (url, options) => {
      requests.push([url, options.method]);
      return {status, ok:status === 200, headers:{get: k => k === 'X-App-Recovery' ? sessionState : headers[k] ?? null},
        json: async () => ({lease:'test-lease',sdp:'remote'})};
    },
  };
  runInNewContext(source, env);
  controls.code.value = 'simulated-code';
  const advance = ms => {
    clock += ms;
    for (const [callback, due] of [...timers]) {
      if (clock >= due) { timers.delete(callback); callback(); }
    }
  };
  return {controls, requests, inputs, channels, advance, connect: () => controls.login.onsubmit({preventDefault:noop})};
}

test('授权失败限速显示实际秒数，主机忙不误报输错授权码，倒计时不自动登录', async () => {
  for (const [status, headers, seconds, message] of [
    [429, {'Retry-After':'17'}, 17, /授权码校验失败次数过多/],
    [503, {'Retry-After':'2','X-App-Window-State':'busy'}, 2, /RDP 已断开，应用主机正忙/],
    [429, {}, 60, /主机正忙或授权码尝试次数过多/],
  ]) {
    const v = viewer(status, 'disconnected', headers);
    await v.connect();
    assert.match(v.controls.status.textContent, message);
    assert.ok(v.controls.status.textContent.includes(`${seconds} 秒`));
    assert.equal(v.controls.code.value, '');
    assert.equal(v.controls.join.disabled, true);
    await v.connect();
    v.advance(1000);
    assert.ok(v.controls.status.textContent.includes(`${seconds - 1} 秒`));
    v.advance(60000);
    assert.equal(v.controls.join.disabled, false);
    assert.equal(v.requests.length, 1);
  }
});

test('应用凭据无效时不展示恢复入口', async () => {
  const v = viewer(403, 'locked');
  await v.connect();
  assert.ok(v.controls.recovery.hidden);
  assert.equal(v.controls.login.hidden, false);
  assert.match(v.controls.status.textContent, /授权码错误/);
});

test('远程桌面不可用时显示检查结果，取消和重连均不重试凭据', async () => {
  for (const [state, reason] of [['disconnected', /已断开/], ['locked', /已锁屏/], ['manual', /核对原 Windows 会话/], ['other', /核对原 Windows 会话/]]) {
    const v = viewer(423, state);
    await v.connect();
    assert.equal(v.controls.recovery.hidden, false);
    assert.equal(v.controls.deviceProof.hidden, true);
    assert.match(v.controls.recoveryService.textContent, reason);
    assert.equal(v.controls.code.value, '');
    assert.doesNotMatch(v.controls.recoveryService.textContent + markup, /完整版|TailRemote\.exe|启用解锁服务/);
    v.controls[state === 'locked' ? 'retryApp' : 'cancelRecovery'].onclick();
    assert.equal(v.controls.login.hidden, false);
    assert.deepEqual(v.requests, [['/app/test/offer','POST']]);
  }
});

test('还原期间丢弃输入，收到就绪后才允许操作；断开时释放原租约', async () => {
  const v = viewer(200);
  await v.connect();
  const video = v.controls.screen;
  Object.assign(video, {videoWidth:640,readyState:2});
  v.channels[0].onopen();
  const notify = data => v.channels[0].onmessage({data});
  const key = () => video.onkeydown({key:'a', code:'KeyA',preventDefault(){}});
  notify('app-restoring');
  assert.equal(v.controls.windowRestore.hidden, false);
  key();
  assert.equal(v.inputs.length, 0);
  notify('app-restored');
  assert.ok(v.controls.windowRestore.hidden);
  key();
  assert.equal(v.inputs.length, 1);
  notify('app-desktop-unavailable');
  assert.equal(v.controls.recovery.hidden, false);
  assert.deepEqual(v.requests, [['/app/test/offer','POST'],['/app/test/session','DELETE']]);
  notify('app-restoring');
  assert.ok(v.controls.windowRestore.hidden);
});

test('点击 FPS 分别显示采集、编码和解码值，切换会话后不沿用旧数据', async () => {
  const v = viewer(200);
  await v.connect();
  const notify = data => v.channels[0].onmessage({data});
  const {fps, fpsToggle, rateDetail} = v.controls;
  fps.textContent = '23';
  assert.equal(rateDetail.hidden, true);
  notify('app-video-stats paint 30 29');
  fpsToggle.onclick();
  assert.equal(rateDetail.hidden, false);
  assert.equal(rateDetail.textContent, '快速离屏 · 采集 30 · 编码 29 · 解码 23 FPS');
  notify('app-video-stats full 15 14');
  assert.match(rateDetail.textContent, /兼容离屏 · 采集 15/);
  notify('app-video-stats error 7777 1');
  assert.match(rateDetail.textContent, /兼容离屏 · 采集 15/);
  notify('app-unlocked');
  assert.match(rateDetail.textContent, /正在采样/);
  notify('app-video-stats wgc 29 29');
  assert.match(rateDetail.textContent, /WGC · 采集 29/);
  assert.equal(fps.textContent, '23');
  notify('app-taken-over');
  assert.equal(rateDetail.hidden, true);
});
