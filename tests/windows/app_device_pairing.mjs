import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { createInterface } from 'node:readline';
import { createOwnerDevice } from '../../windows/apps/viewer/owner-device.js';

// 内存 DOM 加原生 Web Crypto，不启动系统浏览器，不接触用户配置或真实 Windows 会话。
globalThis.document = {hidden: false};
const controls = {};
const element = id => controls[id] ??= { focus() {}, showModal() { this.open = true; }, close() { this.open = false; } };
let active = {lease:'fixture-A'};
let sent;
globalThis.fetch = async (url, options) => {
  assert.equal(url, '/app/desk/device');
  if (active) assert.equal(options.headers['X-App-Lease'], active.lease);
  else {
    assert.equal(options.headers['X-App-Device-Check'], JSON.parse(options.body).nonce);
    assert.ok(!('X-App-Lease' in options.headers));
  }
  assert.equal(options.credentials, 'omit');
  sent = JSON.parse(options.body);
  assert.deepEqual(Object.keys(sent).sort(), ['key','nonce','signature']);
  return {status:active ? 202 : 204};
};
const device = createOwnerDevice({$:element, app:'desk', active:() => active, release:() => {}});
const host = spawn(process.argv[2], [], {stdio:['pipe','pipe','inherit'], windowsHide:true});
const exit = once(host, 'exit');
const lines = createInterface({input:host.stdout})[Symbol.asyncIterator]();
const read = async () => {
  const line = await lines.next();
  assert.ok(!line.done, '校验进程未返回预期消息');
  return line.value;
};
try {
  for (const mode of ['pair', 'check']) {
    const nonce = await read();
    assert.match(nonce, /^[a-f0-9]{64}$/);
    sent = null;
    device.receive(active, `app-device:${mode}:${nonce}`);
    assert.equal(device.open, true);
    assert.equal(sent, null, '仅收到邀请不能自动签名');
    await controls.deviceAccept.onclick();
    assert.equal(sent.nonce, nonce);
    assert.match(sent.key, /^04[a-f0-9]{128}$/);
    assert.match(sent.signature, /^[a-f0-9]{128}$/);
    host.stdin.write(`${sent.key} ${sent.signature}\n`);
    if (mode === 'pair') {
      assert.equal(await read(), controls.deviceTag.textContent);
      controls.deviceBack.onclick();
      assert.equal(device.open, false);
      // 审批回执未到时，不能把显示过核对码误作已经批准。
      device.showRecovery(nonce);
      assert.equal(controls.deviceProof.hidden, true);
      device.receive(active, `app-device:paired:${'0'.repeat(64)}`);
      device.showRecovery(nonce);
      assert.equal(controls.deviceProof.hidden, true);
    }
    device.receive(active, `app-device:${mode === 'pair' ? 'paired' : 'verified'}:${nonce}`);
    if (mode === 'check') assert.match(controls.deviceNote.textContent, /已核验/);
    device.close();
    if (mode === 'pair') {
      active = null;
      const presence = await read();
      device.showRecovery(presence);
      assert.equal(controls.deviceProof.hidden, false);
      sent = null;
      await controls.deviceProof.onclick();
      assert.equal(sent.nonce, presence);
      host.stdin.write(`${sent.key} ${sent.signature}\n`);
      assert.match(controls.deviceResult.textContent, /没有解锁 Windows/);
      sent = null;
      await controls.deviceProof.onclick();
      assert.equal(sent, null, '同一挑战只允许提交一次');
      device.resetRecovery();
    }
    active = {lease:'fixture-B'};
  }
  // 为相同用途签名但未在桌面获批的另一把密钥，必须被本机拒绝。
  const nonce = await read();
  const keys = await crypto.subtle.generateKey({name:'ECDSA',namedCurve:'P-256'}, false, ['sign','verify']);
  const raw = await crypto.subtle.exportKey('raw', keys.publicKey);
  const signature = await crypto.subtle.sign({name:'ECDSA',hash:'SHA-256'}, keys.privateKey,
    new TextEncoder().encode('TailRemote Apps check v1:' + nonce));
  host.stdin.end(`${Buffer.from(raw).toString('hex')} ${Buffer.from(signature).toString('hex')}\n`);
  assert.equal((await exit)[0], 0);
  console.log('PASS: 手机 Web Crypto 与 Windows CNG 配对、批准、原页面复核以及失效检查');
} finally {
  device.close();
  if (host.exitCode === null) host.kill();
}
