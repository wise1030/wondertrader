/* FutuConsole P1-Lite 只读前端 — 纯原生 JS，无外部 CDN，1Hz WS + 2s HTTP 兜底 */
(function () {
  "use strict";

  let lastState = null;
  let eventsBuf = [];
  let stratFilter = "ALL";
  let evtTypeFilter = "ALL";
  let evtLabelFilter = "ALL";
  let ws = null;
  let wsAlive = false;
  let pollTimer = null;

  const $ = (id) => document.getElementById(id);

  function esc(s) {
    return String(s == null ? "" : s)
      .replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;").replace(/'/g, "&#39;");
  }

  function fmtNum(v, d = 2) {
    if (v === null || v === undefined || isNaN(Number(v))) return "-";
    const n = Number(v);
    if (d === 0) return n.toFixed(0); // 整数不套小数正则，避免把 100 抹成 1
    const s = n.toFixed(d);
    return s.replace(/(\.\d*?[1-9])0+$/, "$1").replace(/\.0+$/, "");
  }

  function fmtFixed(v, d = 1) {
    if (v === null || v === undefined || isNaN(Number(v))) return "-";
    return Number(v).toFixed(d);
  }

  function pnlCls(v) { return Number(v) > 0 ? "pos" : (Number(v) < 0 ? "neg" : "neutral"); }

  function hhmmss(ms) {
    if (!ms) return "-";
    const d = new Date(Number(ms));
    return d.toTimeString().slice(0, 8) + "." + String(d.getMilliseconds()).padStart(3, "0").slice(0, 2);
  }

  function srcBadge(src) {
    if (!src) return "";
    const labelMap = {
      "contract-hotparam": "合约热参",
      "contract-config": "合约静态",
      "global-hotparam": "全局热参",
      "global-config": "全局静态"
    };
    return '<span class="src-badge src-' + esc(src) + '">' + esc(labelMap[src] || src) + "</span>";
  }

  function phasePillCls(snap) {
    const e = snap.engine || {};
    if (e.halted && e.halt_category_str === "IRREVERSIBLE") return "pill-red";
    if (e.halted || e.qphase_str === "RISK_HALTED") return "pill-amber";
    if (e.phase_str === "CLOSEOUT" || e.closeout_sub !== 0) return "pill-blue";
    if (e.qphase_str !== "NORMAL") return "pill-amber";
    return "pill-green";
  }

  function phaseText(snap) {
    const e = snap.engine || {};
    if (e.halted) return "风控停机 " + (e.halt_category_str === "IRREVERSIBLE" ? "(不可逆)" : "(可逆)");
    if (e.phase_str === "CLOSEOUT") return "收盘平仓 " + (e.closeout_str || "");
    if (e.qphase_str === "NORMAL") return "正常报价";
    const m = { TOXICITY: "毒性暂停", MARKET: "波动暂停", ERROR: "下单错误退避", RISK_HALTED: "风控暂停" };
    return m[e.qphase_str] || e.qphase_str || "未知";
  }

  function linkDot(st) {
    if (st === "connected") return '<span class="dot g"></span>';
    if (st === "connecting" || st === "authenticating") return '<span class="dot a"></span>';
    if (st === "auth_failed") return '<span class="dot r"></span>';
    return '<span class="dot gray"></span>';
  }

  function renderHeader(st) {
    const badges = (st.strategies || []).map(function (s) {
      return '<span class="pill">' + linkDot(s.status) + esc(s.label) + " <span style='color:var(--muted)'>" + esc(s.status) + "</span></span>";
    }).join("");
    $("link-badges").innerHTML = badges;
    if (st.monsvrUrl) {
      $("monsvr-link").href = st.monsvrUrl;
    }
  }

  function renderAlerts(st) {
    const out = [];
    (st.strategies || []).forEach(function (s) {
      const name = s.label;
      if (s.status !== "connected" || !s.snapshot) {
        out.push('<div class="alert-bar amber">⚠ ' + esc(name) + " 上游桥链路未就绪（状态: " + esc(s.status) +
          "）—— 若进程正在重启属短暂现象；持续未恢复请检查策略日志与 ui.port 配置。页面展示的是最近一次缓存快照。</div>");
        return;
      }
      const age = s.snapshotAgeMs;
      const e = s.snapshot.engine || {};
      const p = s.snapshot.portfolio || {};
      if (age !== null && age > 3000) {
        out.push('<div class="alert-bar amber">⚠ ' + esc(name) + " 快照已 " + Math.round(age / 1000) +
          " 秒未更新（策略回调可能静默/积压/非交易时段无 tick）。最新推送年龄按产生时间计。</div>");
      }
      if (e.halted) {
        const irre = e.halt_category_str === "IRREVERSIBLE";
        out.push('<div class="alert-bar ' + (irre ? "red" : "amber") + '">' + (irre ? "⛔" : "⚠") +
          " " + esc(name) + " 处于 " + esc(e.halt_category_str) + " 停机（日亏 " + fmtFixed(p.daily_pnl, 0) +
          "，口径 " + (p.daily_pnl_basis === "close" ? "昨收锚" : "镜像") + "）—— 详见事件流与风控状态。</div>");
      }
      if (!e.close_basis_valid) {
        out.push('<div class="alert-bar amber">⚠ ' + esc(name) +
          " 日亏昨收锚缺失/持仓恢复未就绪（close_basis_valid=false）—— 当前日亏用镜像口径仅供展示，日亏/回撤强平已按规则降级 REVERSIBLE 保护。</div>");
      }
    });
    $("global-alerts").innerHTML = out.join("");
  }

  function renderCards(st) {
    const cards = (st.strategies || []).map(function (s) {
      if (!s.snapshot) {
        return '<div class="scard"><div class="scard-top"><div class="scard-title">' + esc(s.label) +
          '</div><span class="phase-pill pill-gray">' + esc(s.status) + '</span></div><div class="empty">尚无快照</div></div>';
      }
      const snap = s.snapshot;
      const e = snap.engine || {};
      const p = snap.portfolio || {};
      const age = s.snapshotAgeMs;
      const basisBadge = p.daily_pnl_basis === "close"
        ? '<span class="basis-badge basis-close">昨收锚</span>'
        : '<span class="basis-badge basis-mirror">镜像口径</span>';
      const lossUtilPct = Math.min(100, Math.max(0, (p.loss_util || 0) * 100));
      const deltaUtilPct = Math.min(100, Math.max(0, (p.delta_util || 0) * 100));
      const lossBarCls = lossUtilPct >= 80 ? "crit" : (lossUtilPct >= 50 ? "warn" : "");

      return '<div class="scard">' +
        '<div class="scard-top">' +
          '<div class="scard-title">' + esc(s.label) + ' <span class="sid">' + esc(snap.sid) + " · T" + esc(snap.tdate) + '</span></div>' +
          '<span class="phase-pill ' + phasePillCls(snap) + '">' + esc(phaseText(snap)) + '</span>' +
        '</div>' +
        '<div class="kpi-row">' +
          '<div class="kpi"><div class="lbl">日亏基准 PnL（与风控同源）</div><div class="val ' + pnlCls(p.daily_pnl) + '">' +
            fmtFixed(p.daily_pnl, 0) + basisBadge + '</div></div>' +
          '<div class="kpi"><div class="lbl">日亏限 max_loss</div><div class="val">' + fmtFixed(p.max_loss, 0) +
            '<div class="bar-wrap"><div class="bar-fill ' + lossBarCls + '" style="width:' + lossUtilPct + '%"></div></div></div></div>' +
          '<div class="kpi"><div class="lbl">总 Delta / 软限</div><div class="val">' + fmtFixed(p.total_delta, 1) + " / " + fmtFixed(p.max_delta_soft, 0) +
            '<div class="bar-wrap"><div class="bar-fill" style="width:' + deltaUtilPct + '%"></div></div></div></div>' +
        '</div>' +
        '<div class="meta-grid">' +
          '<div class="meta-item"><span class="k">qphase / phase</span><span class="v">' + esc(e.qphase_str) + " / " + esc(e.phase_str) + '</span></div>' +
          '<div class="meta-item"><span class="k">closeout 子态</span><span class="v">' + esc(e.closeout_str) + '</span></div>' +
          '<div class="meta-item"><span class="k">积压等级 backlog</span><span class="v">' + esc(e.backlog_level) + '</span></div>' +
          '<div class="meta-item"><span class="k">锚/成本基标志</span><span class="v">' +
            (e.close_basis_valid ? '<span style="color:var(--green)">锚正常</span>' : '<span style="color:var(--amber)">锚缺失</span>') + " / " +
            (e.cost_basis_stale ? '<span style="color:var(--amber)">stale</span>' : "正常") + '</span></div>' +
          '<div class="meta-item"><span class="k">快照年龄</span><span class="v">' +
            (age === null ? "-" : Math.round(age) + " ms") + '</span></div>' +
          '<div class="meta-item"><span class="k">锚定合约 anchor</span><span class="v">' + esc(e.anchor_code || "-") + '</span></div>' +
          '<div class="meta-item"><span class="k">累计 tick / 浮盈镜像</span><span class="v">' + esc(e.tick_count) + " / " + fmtFixed(p.unrealized_pnl, 0) + '</span></div>' +
          '<div class="meta-item"><span class="k">UI 事件丢弃计数</span><span class="v">' + esc((snap.ui_health && snap.ui_health.evt_dropped) || 0) + '</span></div>' +
        '</div>' +
      '</div>';
    });
    $("strategy-cards").innerHTML = cards.join("");
  }

  function renderStrategyFilter(st) {
    const labels = (st.strategies || []).map(function (s) { return s.label; });
    const html = ['<button class="fbtn' + (stratFilter === "ALL" ? " active" : "") + '" data-s="ALL">全部</button>']
      .concat(labels.map(function (l) {
        return '<button class="fbtn' + (stratFilter === l ? " active" : "") + '" data-s="' + esc(l) + '">' + esc(l) + "</button>";
      })).join("");
    $("strategy-filter").innerHTML = html;

    const sel = $("evt-strategy-filter");
    const cur = sel.value || "ALL";
    sel.innerHTML = '<option value="ALL">全部策略</option>' + labels.map(function (l) {
      return '<option value="' + esc(l) + '"' + (cur === l ? " selected" : "") + ">" + esc(l) + "</option>";
    }).join("");
  }

  function renderContracts(st) {
    const rows = [];
    (st.strategies || []).forEach(function (s) {
      if (stratFilter !== "ALL" && s.label !== stratFilter) return;
      if (!s.snapshot || !s.snapshot.contracts) return;
      s.snapshot.contracts.forEach(function (c) {
        const ts = Number(c.tick_size) || 1;
        const widthT = (c.bid1 > 0 && c.ask1 > 0) ? ((c.ask1 - c.bid1) / ts).toFixed(1) : "-";
        const age = c.md_age_ms;
        let ageHtml = '<span style="color:var(--muted)">无tick</span>';
        if (typeof age === "number" && age >= 0) {
          const col = age < 1500 ? "var(--green)" : (age < 5000 ? "var(--amber)" : "var(--red)");
          ageHtml = '<span style="color:' + col + '">' + (age < 10000 ? age + "ms" : (age / 1000).toFixed(1) + "s") + "</span>";
        }
        const precloseHtml = c.preclose > 0 ? fmtNum(c.preclose) : '<span style="color:var(--amber)">0(缺失)</span>';
        const posDiff = Math.abs(Number(c.position) - Number(c.shadow_net)) > 1e-6;
        const marks = [];
        if (!c.close_basis_ok) marks.push('<span class="mark mark-warn">preclose缺</span>');
        if (c.shadow_stale) marks.push('<span class="mark mark-warn">shadow_stale</span>');
        if (!c.is_active) marks.push('<span class="mark">非活跃</span>');
        if (c.position !== 0 || c.shadow_net !== 0) {
          if (posDiff) marks.push('<span class="mark mark-warn">双账差</span>');
        }
        if (marks.length === 0) marks.push('<span class="mark mark-ok">正常</span>');

        rows.push("<tr>" +
          "<td>" + esc(s.label) + "</td>" +
          "<td style='color:var(--accent)'>" + esc(c.code) + "</td>" +
          "<td class='num'>" + fmtNum(c.last_price) + "</td>" +
          "<td class='num'>" + fmtNum(c.bid1) + "</td>" +
          "<td class='num'>" + fmtNum(c.ask1) + "</td>" +
          "<td class='num'>" + widthT + "</td>" +
          "<td class='num'>" + precloseHtml + "</td>" +
          "<td class='num'>" + ageHtml + "</td>" +
          "<td class='num'>" + fmtFixed(c.position, 0) + "</td>" +
          "<td class='num' style='" + (posDiff ? "color:var(--amber)" : "") + "'>" + fmtFixed(c.shadow_net, 0) + "</td>" +
          "<td class='num'>" + fmtFixed(c.pos_bod, 0) + "</td>" +
          "<td class='num " + pnlCls(c.daily_pnl) + "'>" + fmtFixed(c.daily_pnl, 0) + "</td>" +
          "<td class='num'>" + fmtNum(c.base_spread) + srcBadge(c.base_spread_src) + "</td>" +
          "<td class='num'>" + fmtNum(c.base_qty) + srcBadge(c.base_qty_src) + "</td>" +
          "<td>" + marks.join("") + "</td>" +
        "</tr>");
      });
    });
    $("contracts-body").innerHTML = rows.length ? rows.join("") : '<tr><td colspan="15" class="empty">无匹配合约快照</td></tr>';
  }

  function validRange(v, lo, hi) {
    const n = Number(v);
    return v !== null && v !== undefined && isFinite(n) && n >= lo && n <= hi;
  }

  function renderCompare(st) {
    const y = st.yaml || { hotparams: {}, static_config: {} };
    const rows = [];
    let latestMtime = 0;
    (st.strategies || []).forEach(function (s) {
      if (stratFilter !== "ALL" && s.label !== stratFilter) return;
      const hp = (y.hotparams || {})[s.label] || {};
      const sid = s.snapshot ? s.snapshot.sid : null;
      const stCfg = (y.static_config || {})[sid] || {};
      const stC = stCfg.contracts || {};
      if (hp.mtime_ms && hp.mtime_ms > latestMtime) latestMtime = hp.mtime_ms;

      const cs = (s.snapshot && s.snapshot.contracts) ? s.snapshot.contracts : [];
      if (!cs.length) {
        // 无快照时也列出 yaml 文件已配 per-合约键供参考
        Object.keys(hp.per_contract || {}).forEach(function (code) {
          const pc = hp.per_contract[code];
          rows.push("<tr><td>" + esc(s.label) + " / " + esc(code) + " (仅yaml)</td><td class='num'>" + fmtNum(pc.base_spread) +
            "</td><td class='num'>-</td><td class='num'>" + fmtNum(pc.base_qty) + "</td><td class='num'>-</td><td><span class='mark mark-warn'>未连接</span></td></tr>");
        });
        return;
      }

      cs.forEach(function (c) {
        const pc = (hp.per_contract || {})[c.code] || {};
        const sc = stC[c.code] || {};
        // 与 C++ resolveQuotingParams + param_spec 同规则的期望计算
        let expBs, expBsSrc;
        if (validRange(pc.base_spread, 0.5, 20)) { expBs = Number(pc.base_spread); expBsSrc = "contract-hotparam"; }
        else if (validRange(sc.baseSpread, 1e-9, 1e9) && Number(sc.baseSpread) >= 0.5 && Number(sc.baseSpread) <= 20) { expBs = Number(sc.baseSpread); expBsSrc = "contract-config"; }
        else if (validRange(hp.base_spread, 0.5, 20)) { expBs = Number(hp.base_spread); expBsSrc = "global-hotparam"; }
        else { expBs = stCfg.baseSpread != null ? Number(stCfg.baseSpread) : null; expBsSrc = "global-config"; }

        let expBq, expBqSrc;
        if (validRange(pc.base_qty, 1e-6, 100)) { expBq = Number(pc.base_qty); expBqSrc = "contract-hotparam"; }
        else if (validRange(sc.baseQty, 1e-6, 100)) { expBq = Number(sc.baseQty); expBqSrc = "contract-config"; }
        else if (validRange(hp.base_qty, 1e-6, 100)) { expBq = Number(hp.base_qty); expBqSrc = "global-hotparam"; }
        else { expBq = stCfg.baseQty != null ? Number(stCfg.baseQty) : null; expBqSrc = "global-config"; }

        const hasBaseline = expBs !== null && expBq !== null;
        const bsOk = expBs === null || Math.abs(Number(c.base_spread) - expBs) < 1e-6;
        const bqOk = expBq === null || Math.abs(Number(c.base_qty) - expBq) < 1e-6;
        const bothOk = hasBaseline && bsOk && bqOk;

        rows.push("<tr>" +
          "<td>" + esc(s.label) + " / " + esc(c.code) + "</td>" +
          "<td class='num" + (bsOk ? "" : " cell-mismatch") + "'>" + fmtNum(expBs) + srcBadge(expBsSrc) + "</td>" +
          "<td class='num'>" + fmtNum(c.base_spread) + "</td>" +
          "<td class='num" + (bqOk ? "" : " cell-mismatch") + "'>" + fmtNum(expBq) + srcBadge(expBqSrc) + "</td>" +
          "<td class='num'>" + fmtNum(c.base_qty) + "</td>" +
          "<td>" + (!hasBaseline ? '<span class="mark">基准缺失</span>' : (bothOk ? '<span class="mark mark-ok">一致</span>' : '<span class="mark mark-warn">存在偏差</span>')) + "</td>" +
        "</tr>");
      });
    });
    $("yaml-mtime").textContent = latestMtime ? ("yaml 文件 mtime: " + hhmmss(latestMtime) + " (5s 刷新只读缓存)") : "读取 yaml 中...";
    $("compare-body").innerHTML = rows.length ? rows.join("") : '<tr><td colspan="6" class="empty">暂无合约</td></tr>';
  }

  function renderEvents(st) {
    const evtTypes = { trade: "成交", phase_change: "相位", halt_change: "停机", closeout: "收盘", backlog: "积压", basis_change: "日亏锚" };
    let droppedSum = 0, noClientSum = 0;
    (st.strategies || []).forEach(function (s) {
      if (s.snapshot && s.snapshot.ui_health) {
        droppedSum += Number(s.snapshot.ui_health.evt_dropped || 0);
        noClientSum += Number(s.snapshot.ui_health.evt_no_client || 0);
      }
    });
    $("evt-health").textContent = "环满丢弃 " + droppedSum + " / 无监听未投递 " + noClientSum +
      "（无人连接时不缓存事件，仅看最新快照）";

    const filtered = eventsBuf.filter(function (e) {
      if (evtTypeFilter !== "ALL" && e.etype !== evtTypeFilter) return false;
      if (evtLabelFilter !== "ALL" && e.label !== evtLabelFilter) return false;
      return true;
    }).slice(-220).reverse();

    $("events-body").innerHTML = filtered.length ? filtered.map(function (e) {
      return "<tr>" +
        "<td>" + hhmmss(e.ts) + "</td>" +
        "<td>" + esc(e.label) + "</td>" +
        "<td><span class='etype etype-" + esc(e.etype) + "'>" + esc(evtTypes[e.etype] || e.etype) + "</span></td>" +
        "<td>" + esc(e.code || "-") + "</td>" +
        "<td style='font-family:inherit'>" + esc(e.text || "") + "</td>" +
      "</tr>";
    }).join("") : '<tr><td colspan="5" class="empty">暂无匹配事件</td></tr>';
  }

  function renderAll() {
    if (!lastState) return;
    renderHeader(lastState);
    renderAlerts(lastState);
    renderCards(lastState);
    renderStrategyFilter(lastState);
    renderContracts(lastState);
    renderCompare(lastState);
    renderEvents(lastState);
    $("footer-meta").textContent = "最后更新: " + hhmmss(lastState.ts);
  }

  function applyState(msg) {
    lastState = msg;
    if (msg.resetEvents) {
      eventsBuf = (msg.events || []).slice();
    } else if (Array.isArray(msg.events) && msg.events.length) {
      const maxOld = eventsBuf.length ? eventsBuf[eventsBuf.length - 1].midSeq : 0;
      (msg.events || []).forEach(function (e) {
        if (e.midSeq > maxOld) eventsBuf.push(e);
      });
    }
    if (eventsBuf.length > 1200) eventsBuf = eventsBuf.slice(-1000);
    renderAll();
  }

  function connectWs() {
    const u = new URL("ws", document.baseURI);
    u.protocol = location.protocol === "https:" ? "wss:" : "ws:";
    const url = u.toString();
    try {
      ws = new WebSocket(url);
    } catch (e) {
      scheduleReconnect();
      return;
    }
    ws.onopen = function () {
      wsAlive = true;
      $("conn-mode").textContent = "WebSocket 实时";
      $("conn-mode").className = "conn-mode ok";
      if (pollTimer) { clearInterval(pollTimer); pollTimer = null; }
    };
    ws.onmessage = function (ev) {
      try {
        const msg = JSON.parse(ev.data);
        if (msg.type === "state") applyState(msg);
      } catch (e) { /* ignore malformed frame */ }
    };
    ws.onclose = function () {
      wsAlive = false;
      $("conn-mode").textContent = "WS断开·HTTP轮询";
      $("conn-mode").className = "conn-mode err";
      startHttpPoll();
      scheduleReconnect();
    };
    ws.onerror = function () {
      try { ws.close(); } catch (e) {}
    };
  }

  function scheduleReconnect() {
    setTimeout(connectWs, 3000);
  }

  function startHttpPoll() {
    if (pollTimer) return;
    pollTimer = setInterval(async function () {
      if (wsAlive) return;
      try {
        const r = await fetch(new URL("api/state", document.baseURI), { credentials: "same-origin" });
        if (!r.ok) return;
        const msg = await r.json();
        applyState(msg);
      } catch (e) {}
    }, 2000);
  }

  $("strategy-filter").addEventListener("click", function (e) {
    const b = e.target.closest("button");
    if (!b || !b.getAttribute("data-s")) return;
    stratFilter = b.getAttribute("data-s");
    if (lastState) {
      renderStrategyFilter(lastState);
      renderContracts(lastState);
      renderCompare(lastState);
    }
  });
  $("evt-type-filter").addEventListener("change", function (e) {
    evtTypeFilter = e.target.value;
    if (lastState) renderEvents(lastState);
  });
  $("evt-strategy-filter").addEventListener("change", function (e) {
    evtLabelFilter = e.target.value;
    if (lastState) renderEvents(lastState);
  });

  startHttpPoll();
  connectWs();
})();
