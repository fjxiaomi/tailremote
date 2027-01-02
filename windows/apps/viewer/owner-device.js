// 密钥只属于本标签页。重连不刷新页面即可继续核验；关闭或刷新后必须由电脑端重新批准。
const hex = bytes => Array.from(new Uint8Array(bytes), x => x.toString(16).padStart(2, '0')).join('');

export function createOwnerDevice({ $, app, active, release }) {
  const dialog = $('deviceDialog');
  const accept = $('deviceAccept');
  const back = $('deviceBack');
  const tag = $('deviceTag');
  const note = $('deviceNote');
  const title = $('deviceTitle');
  const proof = $('deviceProof');
  const result = $('deviceResult');
  let key = null, pending = null, recovery = null;

  // 无视频连接时只能核验当前页面。挑战由电脑在本轮检查中发出，不能用于登录 Windows 或操作应用。
  function resetRecovery() {
    recovery?.abort.abort();
    recovery = null;
    proof.hidden = result.hidden = true;
    result.textContent = '';
  }

  function showRecovery(nonce) {
    resetRecovery();
    if (!key || typeof nonce !== 'string' || !/^[0-9a-f]{64}$/.test(nonce)) return;
    recovery = {nonce, abort:new AbortController()};
    proof.hidden = proof.disabled = false;
  }

  proof.onclick = async () => {
    const request = recovery;
    if (!request || request.used || document.hidden || active()) return;
    request.used = true;
    proof.disabled = true;
    result.hidden = false;
    result.textContent = '正在核验原手机页面…';
    try {
      const raw = await crypto.subtle.exportKey('raw', key.publicKey);
      const signature = await crypto.subtle.sign({name:'ECDSA', hash:'SHA-256'}, key.privateKey,
        new TextEncoder().encode('TailRemote Apps presence v1:' + request.nonce));
      if (request !== recovery || active()) return;
      const response = await fetch(`/app/${app}/device`, {
        method:'POST', signal:request.abort.signal, credentials:'omit',
        headers:{'Content-Type':'application/json', 'X-App-Device-Check':request.nonce},
        body:JSON.stringify({nonce:request.nonce, key:hex(raw), signature:hex(signature)}),
      });
      if (request !== recovery) return;
      result.textContent = response.status === 204 ? '已核验原手机页面。此次核验没有解锁 Windows。'
        : '未通过核验或请求已过期。未执行 Windows 登录。';
    } catch {
      if (request === recovery) result.textContent = '核验未完成，未重试。';
    } finally {
      if (request === recovery) proof.hidden = true;
    }
  };

  function close() {
    if (pending) {
      clearTimeout(pending.timer);
      pending.abort.abort();
      pending = null;
    }
    if (dialog.open) dialog.close();
    tag.textContent = '';
    tag.hidden = true;
  }

  function done(text) {
    if (!pending) return;
    pending.finished = true;
    if (!dialog.open) { close(); return; }
    accept.hidden = true;
    back.textContent = '返回应用';
    note.textContent = text;
    back.focus();
  }

  function current(p) {
    return pending === p && !p.finished && active() === p.session;
  }

  function post(p, publicKey, signature) {
    return fetch(`/app/${app}/device`, {
      method: 'POST', signal: signature ? p.abort.signal : undefined, credentials: 'omit',
      headers: { 'Content-Type': 'application/json', 'X-App-Lease': p.session.lease },
      body: JSON.stringify({ nonce:p.nonce, key:publicKey, signature }),
    });
  }

  // 本机发起、手机主动点击后才签名。绝不签署任意文本；用途、编码和随机数长度均固定。
  accept.onclick = async () => {
    const p = pending;
    if (!p || !current(p) || p.started || document.hidden) return;
    p.started = true;
    accept.disabled = true;
    note.textContent = '正在验证此页面…';
    try {
      const subtle = globalThis.crypto?.subtle;
      if (!subtle) throw new Error();
      const candidate = p.pair ? await subtle.generateKey({name:'ECDSA', namedCurve:'P-256'}, false, ['sign','verify']) : key;
      if (!current(p)) return;
      const publicKey = await subtle.exportKey('raw', candidate.publicKey);
      const digest = await subtle.digest('SHA-256', publicKey);
      if (!current(p)) return;
      const prefix = p.pair ? 'TailRemote Apps pair v1:' : 'TailRemote Apps check v1:';
      const signature = await subtle.sign({name:'ECDSA', hash:'SHA-256'}, candidate.privateKey,
        new TextEncoder().encode(prefix + p.nonce));
      if (!current(p)) return;
      p.candidate = candidate;
      tag.textContent = hex(digest).slice(0,12).match(/.{4}/g).join(' ');
      tag.hidden = false;
      accept.hidden = true;
      back.textContent = '返回应用';
      note.textContent = p.pair ? '请在电脑核对以上三组字符。完全相同后，再在电脑端确认配对。' : '等待电脑核验原页面…';
      const response = await post(p, hex(publicKey), hex(signature));
      if (current(p) && response.status !== 202) done('请求已失效，请由机主在电脑端重新发起。');
    } catch {
      if (current(p)) done('无法验证，请检查浏览器的安全连接和加密支持。');
    }
  };

  function dismiss() {
    const p = pending;
    if (p && current(p) && p.candidate) {
      // 用户可在电脑确认前返回游戏；等待同一连接、同一挑战的回执，不能提前把候选密钥设为已配对。
      if (dialog.open) dialog.close();
      tag.textContent = '';
      tag.hidden = true;
      return;
    }
    if (p && current(p)) {
      // 仅通知本次请求已被用户拒绝。不重发签名，也不撤销应用控制连接。
      p.finished = true;
      clearTimeout(p.timer);
      post(p, '', '').catch(() => {});
    }
    close();
  }
  back.onclick = dismiss;
  dialog.oncancel = e => { e.preventDefault(); dismiss(); };

  function receive(session, data) {
    if (session !== active() || !session.lease || typeof data !== 'string') return;
    const match = /^app-device:(pair|check|paired|verified|cancelled):([a-f0-9]{64})$/.exec(data);
    if (!match) return;
    const [, kind, nonce] = match;
    if (kind !== 'pair' && kind !== 'check') {
      if (!pending || !current(pending) || pending.nonce !== nonce) return;
      if (kind === 'cancelled') return done('本次请求已取消或已过期。');
      if (!pending.candidate || (kind === 'paired') !== pending.pair) return;
      if (pending.pair) key = pending.candidate;
      return done(pending.pair ? '电脑已确认配对。请保留当前页面，刷新后需要重新配对。' : '原手机页面已核验。请返回应用并确认画面、点击和按键。');
    }
    if (!dialog.showModal || pending?.nonce === nonce) return;
    close();
    release();
    const pair = kind === 'pair';
    const p = pending = {pair, session, nonce, abort:new AbortController()};
    p.timer = setTimeout(() => { if (p === pending) close(); }, 60000);
    title.textContent = pair ? '配对机主手机' : '验证原手机页面';
    note.textContent = pair ? '仅在你刚刚从电脑发起配对时继续。配对只用于本次恢复检查，不会解锁 Windows。'
      : '确认这是刚才配对的手机页面。不会发送 Windows 密码或解锁电脑。';
    accept.textContent = pair ? '显示核对码' : '验证当前页面';
    accept.hidden = accept.disabled = false;
    back.textContent = '取消';
    dialog.showModal();
    back.focus();
    if (!pair && !key) done('此页面未配对。请使用原标签页，或在电脑端解除后重新配对。');
  }
  return { receive, close, showRecovery, resetRecovery, get open() { return !!dialog.open; } };
}
