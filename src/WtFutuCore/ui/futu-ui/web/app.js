/* FutuConsole 前端（实时监控 + 热参工作台）— 纯原生 JS，无外部 CDN，1Hz WS + 2s HTTP 兜底 */
(function () {
  "use strict";

  let lastState = null;
  let eventsBuf = [];
  let stratFilter = "ALL";
  let evtTypeFilter = "ALL";
  let evtLabelFilter = "ALL";
  let showOptionAlerts = false;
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
    if (snap.closeout_failed_final || e.closeout_failed_final) return "pill-red";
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
    const arr = st.strategies || [];
    let badges;
    if (arr.length <= 6) {
      badges = arr.map(function (s) {
        return '<span class="pill">' + linkDot(s.status) + esc(s.label) + " <span style='color:var(--muted)'>" + esc(s.status) + "</span></span>";
      }).join("");
    } else {
      // 多品种 (>6) 时顶栏桥状态汇总为一个紧凑胶囊，避免 25 个胶囊把顶栏撑成多行
      let online = 0;
      const detailLines = arr.map(function (s) {
        if (s.status === "connected") online++;
        return String(s.label || "") + ": " + String(s.status || "-");
      });
      badges = '<span class="pill" title="' + esc(detailLines.join("\n")) + '">' + linkDot(online === arr.length ? "connected" : "connecting") +
        '桥在线 ' + online + '/' + arr.length + ' <span style="color:var(--muted)">(悬停明细)</span></span>';
    }
    $("link-badges").innerHTML = badges;
    const tag = $("hp-mode-tag");
    if (tag) {
      const anyCtrl = (st.strategies || []).some(function (x) { return !!x.param_control; });
      tag.textContent = anyCtrl ? "热参 UI 可控 (命令通道)" : "热参只读模式 (写开关未开)";
      tag.className = "tag " + (anyCtrl ? "tag-safe" : "tag-ro");
    }
  }

  function isOptionAlert(a) {
    const p = String((a && a.project) || "").toLowerCase();
    const s = String((a && a.source) || "").toLowerCase();
    return p === "option" || s.indexOf("option") === 0;
  }

  function isFinalCloseoutText(t) {
    return String(t || "").indexOf("CLOSEOUT_FAILED_FINAL") >= 0;
  }

  function collectBridgeRiskAlerts(st) {
    const out = [];
    const seen = {};
    const pools = [];
    if (eventsBuf) pools.push(eventsBuf);
    if (st && Array.isArray(st.events)) pools.push(st.events);
    if (st && Array.isArray(st.riskAlerts)) pools.push(st.riskAlerts);
    const strats = (st && st.strategies) || [];
    pools.forEach(function (arr) {
      arr.forEach(function (e) {
        if (!e || (e.etype || e.type) !== "risk_alert") return;
        const key = e.midSeq ? ("mid:" + e.midSeq)
          : ("k:" + (e.label || "") + "|" + (e.ts || 0) + "|" + (e.code || "") + "|" + (e.text || ""));
        if (seen[key]) return;
        seen[key] = true;
        let sid = e.sid || "";
        if (!sid && e.label) {
          const s0 = strats.find(function (x) { return x.label === e.label; });
          if (s0) sid = hpStrategySid(s0) || s0.sid || "";
        }
        if (!sid && e.text) {
          const m = String(e.text).match(/sid[=:\s]+([A-Za-z0-9_.-]+)/);
          if (m) sid = m[1];
        }
        const topic = e.code || "risk_alert";
        const detail = e.text || "";
        out.push({
          kind: "bridge",
          ts: e.ts || 0,
          source: "bridge-risk",
          project: e.project || "futu",
          sid: sid,
          label: e.label || "",
          typeLabel: topic,
          text: (e.code ? ("[" + e.code + "] ") : "") + detail,
          danger: isFinalCloseoutText(detail) || isFinalCloseoutText(topic)
        });
      });
    });
    return out;
  }

  function collectWatchdogMerged(st, includeOption) {
    let wdPool;
    if (!includeOption && (st.futu_watchdog_alerts || st.futuWatchdogAlerts)) {
      wdPool = st.futu_watchdog_alerts || st.futuWatchdogAlerts;
    } else {
      wdPool = st.watchdogAlerts || [];
    }
    const items = [];
    wdPool.forEach(function (x) {
      if (!x) return;
      if (!includeOption && isOptionAlert(x)) return;
      const msg = x.message || "";
      items.push({
        kind: "watchdog",
        ts: x.ts || 0,
        source: x.source || "external",
        project: x.project || "futu",
        sid: x.sid || "",
        label: "",
        typeLabel: x.source || "watchdog",
        text: msg,
        danger: isFinalCloseoutText(msg) || isFinalCloseoutText(x.type)
      });
    });
    collectBridgeRiskAlerts(st).forEach(function (r) {
      if (!includeOption && isOptionAlert(r)) return;
      items.push(r);
    });
    items.sort(function (a, b) { return (b.ts || 0) - (a.ts || 0); });
    return items;
  }

  // 日亏昨收锚状态三态辅助（纯展示层）：preclose 只能随行情 tick->preclose() 下发。
  // 注意：启动早期 pre-ready 的 tick 回调可能已写 last_tick_wall_ms(md_age_ms>=0) 但因未 ready 未入账，此时 tick_count=0、last_price=0，
  // 因此用「是否已有有效价格 last_price>0」判有效行情是否到达（比 md_age_ms 可靠）；尚无有效价格即正常等待首拍态，不弹告警。
  function basisAwaitingFirstTick(c) {
    if (!c || c.close_basis_ok) return false;
    return !(Number(c.last_price) > 0);
  }

  function closeBasisAlertHtml(label, snap, e) {
    if (e.close_basis_valid) return "";
    const cs = (snap && snap.contracts) || [];
    const missing = [];
    for (const c of cs) {
      if (!c.close_basis_ok && !basisAwaitingFirstTick(c)) missing.push(c.code || "?");
    }
    // 休市/盘前未收首拍：所有未就绪合约均未收到 tick → 正常等待态，不弹全局告警黄条
    if (missing.length === 0 && cs.length > 0) return "";
    const scope = missing.length ? ("缺失合约: " + missing.slice(0, 6).join(", ") + (missing.length > 6 ? " 等" + missing.length + "个" : ""))
                                 : "部分合约或持仓锚未就绪";
    return '<div class="alert-bar amber">⚠ ' + esc(label) + " 行情后昨收锚仍不可用（" + esc(scope) +
      "）—— 数值日亏(DAILY_LOSS)强平已按规则自动抑制（不触发日亏停报，避免失真镜像亏损误停）；持仓硬顶/敞口等其他风控正常生效，日亏展示暂用镜像口径。</div>";
  }

  function closeBasisBadgeHtml(snap, e) {
    if (e.close_basis_valid) return '<span style="color:var(--green)">锚正常</span>';
    const cs = (snap && snap.contracts) || [];
    const anyRealMissing = cs.some(function (c) { return !c.close_basis_ok && !basisAwaitingFirstTick(c); });
    if (!anyRealMissing && cs.length > 0) return '<span style="color:var(--muted)">待首拍锚</span>';
    return '<span style="color:var(--amber)">昨收缺失</span>';
  }

  function renderAlerts(st) {
    const out = [];
    const allMerged = collectWatchdogMerged(st, true);
    const finalFailedKeys = {};
    allMerged.forEach(function (it) {
      if (!it.danger) return;
      const ks = [it.sid || "", it.label || ""].filter(function (x) { return !!x; });
      ks.forEach(function (k) { finalFailedKeys[k] = it; });
    });
    (st.strategies || []).forEach(function (s) {
      const name = s.label;
      if (s.status === "sid_mismatch" || s.sid_mismatch) {
        const mm = s.sid_mismatch || {};
        out.push('<div class="alert-bar red">⛔ ' + esc(name) + " 桥身份不匹配（期望 sid=" + esc(mm.expected || "?") +
          "，实际桥 sid=" + esc(mm.actual || "?") + "）——已隔离其数据展示并拒绝对它写热参，请立即检查 config.yaml 的 ui.port 是否与其它策略填重/填错。</div>");
        return;
      }
      const snapCf = s.snapshot || {};
      const snapEng = snapCf.engine || {};
      const sKeys = [s.sid || "", name, (snapCf.sid || "")].filter(function (x) { return !!x; });
      const hitFinalEvt = sKeys.some(function (k) { return !!finalFailedKeys[k]; });
      if (snapCf.closeout_failed_final || snapEng.closeout_failed_final || hitFinalEvt) {
        out.push('<div class="alert-bar red">⛔ ' + esc(name) +
          " CLOSEOUT_FAILED_FINAL 平仓最终失败（closeout 终态失败/重试预算耗尽）—— 请立即人工核查日志与残余持仓并处置！</div>");
      }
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
      const basisAlert = closeBasisAlertHtml(name, s.snapshot || {}, e);
      if (basisAlert) out.push(basisAlert);
    });
    $("global-alerts").innerHTML = out.join("");
  }

  function fmtComma(v) {
    const n = Number(v);
    if (!isFinite(n)) return "-";
    const neg = n < 0 ? "-" : "";
    const s = Math.abs(n).toFixed(0);
    return neg + s.replace(/\B(?=(\d{3})+(?!\d))/g, ",");
  }

  function fmtCompactMoney(v) {
    const n = Number(v);
    if (!isFinite(n)) return "-";
    const abs = Math.abs(n);
    if (abs >= 1e8) return (n / 1e8).toFixed(2) + "亿";
    if (abs >= 1e4) return (n / 1e4).toFixed(1) + "万";
    return fmtFixed(n, 0);
  }

  // 业务化运行状态（纯展示层）：把内部相位枚举翻译为值班可读状态，避免休市时把内部 QUOTING/CLOSEOUT 误读为正在挂单/平仓
  function opsRunStatus(snap) {
    const e = (snap && snap.engine) || {};
    if (snap.closeout_failed_final || e.closeout_failed_final) {
      return { cls: "pill-red", text: "平仓终态失败", sub: "CLOSEOUT_FAILED_FINAL · 立即人工核查处置" };
    }
    if (e.halted) {
      const irre = e.halt_category_str === "IRREVERSIBLE";
      return { cls: irre ? "pill-red" : "pill-amber", text: irre ? "风控停机（不可逆）" : "风控停机（可逆）", sub: "halt=" + (e.halt_category_str || "-") + " · qphase=" + (e.qphase_str || "-") };
    }
    const co = e.closeout_str || "IDLE";
    if (co === "FAILED_FINAL" || co === "FAILED") {
      return { cls: "pill-red", text: "平仓失败", sub: "closeout " + co + " · 请核查日志与残余持仓" };
    }
    if (e.phase_str === "CLOSEOUT" || (co !== "IDLE" && co !== "COMPLETED")) {
      if (e.closeout_sub === 5 || co === "COMPLETED") {
        return { cls: "pill-blue", text: "平仓已完成", sub: "夜盘/收盘平仓已完成 · 下一有效交易时段自动恢复" };
      }
      return { cls: "pill-amber", text: "收盘平仓中", sub: "closeout 子态 " + co + " · 完成后暂停做市报价" };
    }
    if (e.qphase_str === "NORMAL" && e.phase_str === "QUOTING") {
      return { cls: "pill-green", text: "报价状态正常", sub: "内部报价相位正常 · 实际挂单取决于交易时段与行情" };
    }
    const m = { TOXICITY: "毒性暂停", MARKET: "波动暂停", ERROR: "下单错误退避", RISK_HALTED: "风控暂停" };
    return { cls: "pill-amber", text: m[e.qphase_str] || (e.qphase_str || "未知状态"), sub: "qphase=" + (e.qphase_str || "-") + " · phase=" + (e.phase_str || "-") };
  }

  function feedChipHtml(snap) {
    const cs = (snap && snap.contracts) || [];
    let minAge = null, withPrice = 0;
    for (const c of cs) {
      if (Number(c.last_price) > 0) {
        withPrice++;
        const a = Number(c.md_age_ms);
        if (isFinite(a) && a >= 0 && (minAge === null || a < minAge)) minAge = a;
      }
    }
    let cls = "chip muted", text = "行情流: 无有效价(休市/待拍)";
    if (withPrice > 0) {
      if (minAge === null) { cls = "chip info"; text = "行情流: 有价格"; }
      else if (minAge < 1500) { cls = "chip ok"; text = "行情流: 活跃 " + Math.round(minAge) + "ms"; }
      else if (minAge < 5000) { cls = "chip warn"; text = "行情流: 偏慢 " + (minAge / 1000).toFixed(1) + "s"; }
      else { cls = "chip warn"; text = "行情流: 陈旧 " + (minAge / 1000).toFixed(1) + "s"; }
    }
    return '<span class="' + cls + '">' + esc(text) + '</span>';
  }

  let selectedStrategyKey = "";
  let matrixQuery = "";
  const diagOpenMap = {};

  function strategyKeyOf(s) {
    if (!s) return "";
    if (s.snapshot && s.snapshot.sid) return String(s.snapshot.sid);
    return String(s.sid || s.label || "");
  }

  function basisRealMissingCount(snap) {
    const cs = (snap && snap.contracts) || [];
    let n = 0;
    for (const c of cs) { if (!c.close_basis_ok && !basisAwaitingFirstTick(c)) n++; }
    return n;
  }

  function categoryOfStrategy(s) {
    const snap = s.snapshot || {};
    const e = snap.engine || {};
    if (e.halted || snap.closeout_failed_final || e.closeout_failed_final || e.closeout_str === "FAILED" || e.closeout_str === "FAILED_FINAL") return "halt";
    const co = e.closeout_str || "IDLE";
    const qphase = e.qphase_str || "NORMAL";
    if (s.status !== "connected" || s.status === "sid_mismatch" || s.sid_mismatch) return "attn";
    if (qphase !== "NORMAL") return "attn";
    if (co !== "IDLE" && co !== "COMPLETED") return "attn";
    if (basisRealMissingCount(snap) > 0) return "attn";
    const ps = s.param_state;
    if (ps && typeof ps.version === "number" && Number(ps.persisted_version) !== Number(ps.version)) return "attn";
    return "normal"; // 休市无行情/待首拍且持仓同步完成也算运行正常
  }

  function hasAnyPosition(s) {
    const cs = (s.snapshot && s.snapshot.contracts) || [];
    for (const c of cs) { if (Math.abs(Number(c.position) || 0) > 0.001) return true; }
    return false;
  }

  function severityRankOf(s) {
    const snap = s.snapshot || {};
    const e = snap.engine || {};
    if (!s.snapshot || s.status === "sid_mismatch" || s.sid_mismatch || s.status !== "connected") return 0;
    if (snap.closeout_failed_final || e.closeout_failed_final || e.closeout_str === "FAILED_FINAL") return 0;
    if (e.halted || e.closeout_str === "FAILED") return 1;
    if ((e.qphase_str || "NORMAL") !== "NORMAL") return 2;
    const co = e.closeout_str || "IDLE";
    if (co !== "IDLE" && co !== "COMPLETED") return 3;
    if (basisRealMissingCount(snap) > 0) return 4;
    const ps = s.param_state;
    if (ps && typeof ps.version === "number" && Number(ps.persisted_version) !== Number(ps.version)) return 5;
    return 10;
  }

  function getSortedStrategies(st) {
    const arr = (st.strategies || []).slice();
    arr.sort(function (a, b) {
      const ra = severityRankOf(a), rb = severityRankOf(b);
      if (ra !== rb) return ra - rb;
      const la = String(a.label || ""), lb = String(b.label || "");
      return la < lb ? -1 : (la > lb ? 1 : 0);
    });
    return arr;
  }

  function matchesMatrixFilter(s) {
    const f = stratFilter || "ALL";
    if (f === "__NORMAL") { if (categoryOfStrategy(s) !== "normal") return false; }
    else if (f === "__ATTN") { if (categoryOfStrategy(s) !== "attn") return false; }
    else if (f === "__HALT") { if (categoryOfStrategy(s) !== "halt") return false; }
    else if (f === "__POS") { if (!hasAnyPosition(s)) return false; }
    else if (f !== "ALL") { if (String(s.label || "") !== f) return false; }

    const q = (matrixQuery || "").toLowerCase();
    if (!q) return true;
    const snap = s.snapshot || {};
    const codes = ((snap.contracts || []).map(function (c) { return c.code || ""; })).join(" ");
    const hay = (String(s.label || "") + " " + String(s.sid || "") + " " + String(snap.sid || "") + " " + codes).toLowerCase();
    return hay.indexOf(q) >= 0;
  }

  function getFilteredStrategies(st) {
    return getSortedStrategies(st).filter(matchesMatrixFilter);
  }

  function resolveSelectedStrategy(st) {
    const all = st.strategies || [];
    if (!all.length) return null;
    const filtered = getFilteredStrategies(st);
    if (selectedStrategyKey) {
      const inAll = all.find(function (x) { return strategyKeyOf(x) === selectedStrategyKey; });
      if (inAll && (filtered.length === 0 || filtered.some(function (x) { return strategyKeyOf(x) === selectedStrategyKey; }))) return inAll;
    }
    return filtered[0] || all[0];
  }

  function stepDetailStrategy(dir) {
    if (!lastState) return;
    let pool = getFilteredStrategies(lastState);
    if (!pool.length) pool = getSortedStrategies(lastState);
    if (!pool.length) return;
    const cur = resolveSelectedStrategy(lastState);
    const curKey = strategyKeyOf(cur);
    let idx = pool.findIndex(function (x) { return strategyKeyOf(x) === curKey; });
    if (idx < 0) idx = 0;
    const next = (idx + dir + pool.length) % pool.length;
    selectedStrategyKey = strategyKeyOf(pool[next]);
    renderCards(lastState);
    renderContracts(lastState);
  }

  function renderCards(st) {
    const arr = st.strategies || [];
    let nConnected = 0, nNormal = 0, nAttn = 0, nHalt = 0, nCoDone = 0, nCoRun = 0;
    let sumPnl = 0, pnlCnt = 0, mixedBasis = false;
    let closeBasis = true, mirrorBasis = false;
    for (const s of arr) {
      if (s.status === "connected") nConnected++;
      const cat = categoryOfStrategy(s);
      if (cat === "normal") nNormal++; else if (cat === "attn") nAttn++; else nHalt++;
      const e = (s.snapshot && s.snapshot.engine) || {};
      const co = e.closeout_str || "IDLE";
      if (co === "COMPLETED") nCoDone++;
      else if (co !== "IDLE") nCoRun++;
      if (s.snapshot && s.snapshot.portfolio) {
        sumPnl += Number(s.snapshot.portfolio.daily_pnl) || 0;
        pnlCnt++;
        if (s.snapshot.portfolio.daily_pnl_basis === "close") closeBasis = closeBasis && true;
        else mirrorBasis = true;
        if (s.snapshot.portfolio.daily_pnl_basis !== "close" && closeBasis) mixedBasis = true;
      }
    }
    const hasMix = arr.some(function (s) { return s.snapshot && s.snapshot.portfolio && s.snapshot.portfolio.daily_pnl_basis !== "close"; }) &&
                   arr.some(function (s) { return s.snapshot && s.snapshot.portfolio && s.snapshot.portfolio.daily_pnl_basis === "close"; });
    const pnlNote = hasMix ? "昨收/镜像混合口径仅参考" : (mirrorBasis ? "镜像口径仅供参考" : "昨收锚口径");

    function fc(key, label, valHtml, subHtml, color) {
      const clickable = key !== "__CO" && key !== "__PNL";
      const act = (clickable && stratFilter === key) ? " active" : "";
      return '<div class="fleet-card' + (clickable ? "" : " static") + act + '"' + (clickable ? ' data-fstat="' + key + '"' : '') + '>' +
        '<div class="fk">' + label + '</div>' +
        '<div class="fv"' + (color ? ' style="color:' + color + '"' : '') + '>' + valHtml + '</div>' +
        '<div class="fs">' + subHtml + '</div></div>';
    }
    $("fleet-summary").innerHTML =
      fc("ALL", "策略总览（点击筛选）", nConnected + "/" + arr.length, "在线桥 / 配置策略数", "") +
      fc("__NORMAL", "运行正常", String(nNormal), "含休市待首拍正常态", "#22c55e") +
      fc("__ATTN", "需关注", String(nAttn), "暂停/退避/执行中/未落盘", nAttn > 0 ? "#f59e0b" : "") +
      fc("__HALT", "风控停机/失败", String(nHalt), nHalt > 0 ? "需立即核查" : "无停机", nHalt > 0 ? "#ef4444" : "#22c55e") +
      fc("__CO", "Closeout 状态", '<span style="font-size:16px">' + nCoDone + "完成 / " + nCoRun + '进行</span>', "平仓完成待下节不报价", "#60a5fa") +
      fc("__PNL", "策略日亏合计(参考)", '<span style="font-size:19px" class="' + pnlCls(sumPnl) + '">' + fmtFixed(sumPnl, 0) + '</span>', pnlNote, "");

    const filtered = getFilteredStrategies(st);
    const sel = resolveSelectedStrategy(st);
    const selKey = strategyKeyOf(sel);
    $("matrix-count").textContent = "显示 " + filtered.length + " / " + arr.length + " 个策略";

    const mHtml = filtered.map(function (s) {
      const snap = s.snapshot || {};
      const e = snap.engine || {};
      const p = snap.portfolio || {};
      const cs = snap.contracts || [];
      const key = strategyKeyOf(s);
      const stInfo = opsRunStatus(snap);
      const selCls = (sel && key === selKey) ? " selected-row" : "";

      // 行情年龄
      let bestAge = null;
      for (const c of cs) {
        const a = Number(c.md_age_ms);
        if (isFinite(a) && a >= 0 && (bestAge === null || a < bestAge)) bestAge = a;
      }
      let feedHtml;
      if (bestAge === null || !cs.some(function (c) { return Number(c.last_price) > 0; })) {
        feedHtml = '<span style="color:var(--muted)">无有效价</span><div class="m-sub">休市/待拍</div>';
      } else {
        const col = bestAge < 1500 ? "var(--green)" : (bestAge < 5000 ? "var(--amber)" : "var(--red)");
        feedHtml = '<span style="color:' + col + '">' + (bestAge < 10000 ? Math.round(bestAge) + "ms" : (bestAge / 1000).toFixed(1) + "s") + '</span>';
      }

      // closeout / 风控
      const co = e.closeout_str || "-";
      let coHtml;
      if (e.halted) coHtml = '<span style="color:' + (e.halt_category_str === "IRREVERSIBLE" ? "#f87171" : "#fbbf24") + ';font-weight:600">停机(' + esc(e.halt_category_str === "IRREVERSIBLE" ? "不可逆" : "可逆") + ')</span>';
      else if (co === "COMPLETED") coHtml = '<span style="color:#60a5fa">已完成</span><div class="m-sub">' + esc(e.qphase_str || "-") + '</div>';
      else if (co === "IDLE") coHtml = '<span style="color:#94a3b8">IDLE</span><div class="m-sub">' + esc(e.qphase_str || "-") + '</div>';
      else coHtml = '<span style="color:#fbbf24;font-weight:600">' + esc(co) + '</span>';

      // 日亏 PnL + 口径迷你徽标
      const basisMini = e.close_basis_valid
        ? '<span class="basis-mini bm-ok">锚</span>'
        : (basisRealMissingCount(snap) > 0 ? '<span class="basis-mini bm-miss">缺锚</span>' : '<span class="basis-mini bm-wait">待拍</span>');
      const pnlHtml = '<span class="' + pnlCls(p.daily_pnl) + '" style="font-weight:700">' + fmtFixed(p.daily_pnl, 0) + '</span>' + basisMini;

      // 组合 Delta / 软限
      const dSoft = Number(p.max_delta_soft) || 0;
      const dUtil = Math.min(100, Math.max(0, (p.delta_util || 0) * 100));
      const dCls = dUtil >= 90 ? "mini-bar crit" : (dUtil >= 70 ? "mini-bar warn" : "mini-bar");
      const deltaHtml = fmtFixed(p.total_delta, 1) + '<span style="color:var(--muted)">/' + fmtFixed(dSoft, 0) + '</span>' +
        '<div class="' + dCls + '"><div style="width:' + dUtil + '%"></div></div>';

      // 持仓摘要（非零合约前 2 个短代码）
      const posItems = [];
      for (const c of cs) {
        if (Math.abs(Number(c.position) || 0) > 0.001) {
          const shortCode = String(c.code || "").split(".").pop();
          posItems.push(esc(shortCode) + ":" + fmtFixed(c.position, 0));
        }
      }
      const fullPosTitle = posItems.join(", ");
      let posHtml;
      if (!posItems.length) posHtml = '<span style="color:var(--muted)">全部已平(0)</span>';
      else posHtml = '<span class="pos-sum" title="' + esc(fullPosTitle) + '">' + posItems.slice(0, 2).join(", ") + (posItems.length > 2 ? " 等" + posItems.length : "") + '</span>';

      // 热参版本/落盘与覆盖项数
      const ps = s.param_state || null;
      let hpHtml = '<span style="color:var(--muted)">—</span>';
      if (ps && typeof ps.version === "number") {
        const okP = (ps.persisted !== false) && (Number(ps.persisted_version) === Number(ps.version));
        const dotCol = okP ? "#22c55e" : "#f59e0b";
        let ovN = 0;
        if (Array.isArray(ps.params)) { for (const it of ps.params) { if (it && it.overridden) ovN++; } }
        hpHtml = '<span><i class="dot-inline" style="background:' + dotCol + '"></i>v' + esc(ps.version) + '</span>' +
          '<div class="m-sub" style="color:' + (ovN > 0 ? "#fbbf24" : "var(--muted)") + '">覆盖 ' + ovN + (ps.allow_risk ? " · 锁开" : "") + '</div>';
      }

      return '<tr class="matrix-row' + selCls + '" data-select-sid="' + esc(key) + '">' +
        '<td><div class="m-sym">' + esc(s.label) + '</div><div class="m-sid">' + esc(snap.sid || s.sid || "") + '</div></td>' +
        '<td><span class="m-pill ' + stInfo.cls + '">' + esc(stInfo.text) + '</span></td>' +
        '<td>' + feedHtml + '</td>' +
        '<td>' + coHtml + '</td>' +
        '<td class="num">' + pnlHtml + '</td>' +
        '<td class="num">' + deltaHtml + '</td>' +
        '<td>' + posHtml + '</td>' +
        '<td>' + hpHtml + '</td>' +
        '<td><button type="button" class="fbtn btn-xs">详情</button></td>' +
      '</tr>';
    }).join("");

    $("matrix-body").innerHTML = mHtml || '<tr><td colspan="9" class="empty">无匹配筛选条件的策略（可清空搜索或切换「全部」）</td></tr>';
  }

  function renderStrategyFilter(st) {
    const arr = st.strategies || [];
    let nNormal = 0, nAttn = 0, nHalt = 0, nPos = 0;
    for (const s of arr) {
      const c = categoryOfStrategy(s);
      if (c === "normal") nNormal++; else if (c === "attn") nAttn++; else nHalt++;
      if (hasAnyPosition(s)) nPos++;
    }
    const defs = [
      ["ALL", "全部 (" + arr.length + ")"],
      ["__NORMAL", "正常 (" + nNormal + ")"],
      ["__ATTN", "需关注 (" + nAttn + ")"],
      ["__HALT", "停机 (" + nHalt + ")"],
      ["__POS", "有持仓 (" + nPos + ")"]
    ];
    $("strategy-filter").innerHTML = defs.map(function (d) {
      return '<button type="button" class="fbtn' + ((stratFilter || "ALL") === d[0] ? " active" : "") + '" data-s="' + d[0] + '">' + d[1] + '</button>';
    }).join("");

    // 品种快速定位下拉: 仅当品种列表变化时重建 option, 避免每秒刷新干扰下拉操作
    const labels = arr.map(function (s) { return s.label; });
    const key = labels.join("|");
    const jsel = $("matrix-jump-select");
    if (jsel) {
      if (jsel.dataset.labelsKey !== key) {
        jsel.innerHTML = '<option value="">按品种定位…</option>' + labels.map(function (l) {
          return '<option value="' + esc(l) + '">' + esc(l) + '</option>';
        }).join("");
        jsel.dataset.labelsKey = key;
      }
      if (labels.indexOf(stratFilter) >= 0) jsel.value = stratFilter;
      else if (jsel.value && labels.indexOf(jsel.value) < 0) jsel.value = "";
    }

    // 事件流策略下拉: 保持原有行为
    const esel = $("evt-strategy-filter");
    if (esel) {
      let cur = esel.value || "ALL";
      if (cur !== "ALL" && labels.indexOf(cur) < 0) cur = "ALL";
      evtLabelFilter = cur;
      esel.innerHTML = '<option value="ALL">全部策略</option>' + labels.map(function (l) {
        return '<option value="' + esc(l) + '"' + (cur === l ? " selected" : "") + ">" + esc(l) + "</option>";
      }).join("");
    }
  }

  function strategyCardHtml(s, diagKey) {
      if (!s.snapshot) return '<div class="ops-card"><div class="empty">该策略尚无快照</div></div>';
      const snap = s.snapshot;
      const e = snap.engine || {};
      const p = snap.portfolio || {};
      const cs = snap.contracts || [];
      const age = s.snapshotAgeMs;
      const stInfo = opsRunStatus(snap);

      let hasAwaitBasis = false;
      for (const c of cs) { if (basisAwaitingFirstTick(c)) { hasAwaitBasis = true; break; } }
      const basisBadge = p.daily_pnl_basis === "close"
        ? '<span class="basis-badge basis-close">昨收锚</span>'
        : (e.close_basis_valid
          ? '<span class="basis-badge basis-mirror">镜像口径</span>'
          : (hasAwaitBasis ? '<span class="badge-wait">镜像 · 待首拍</span>' : '<span class="basis-badge basis-mirror">镜像 · 缺锚</span>'));
      const lossUtilPct = Math.min(100, Math.max(0, (p.loss_util || 0) * 100));
      const deltaUtilPct = Math.min(100, Math.max(0, (p.delta_util || 0) * 100));
      const lossBarCls = lossUtilPct >= 80 ? "crit" : (lossUtilPct >= 50 ? "warn" : "");
      const deltaBarCls = deltaUtilPct >= 90 ? "crit" : (deltaUtilPct >= 70 ? "warn" : "");

      let minMaxPos = null;
      for (const c of cs) {
        const mp = Number(c.max_position);
        if (isFinite(mp) && mp > 0 && (minMaxPos === null || mp < minMaxPos)) minMaxPos = mp;
      }
      let deltaSub = "";
      if (minMaxPos !== null && Number(p.max_delta_soft) > minMaxPos) {
        deltaSub = '<div class="kpi-sub" style="color:#fbbf24" title="组合软上限高于合约持仓硬顶：触及硬顶时风控会先停报">软限 ' + fmtFixed(p.max_delta_soft, 0) +
          ' &gt; 单合约硬顶 ' + fmtFixed(minMaxPos, 0) + '（达硬顶先停报）</div>';
      } else if (minMaxPos !== null) {
        deltaSub = '<div class="kpi-sub">合约硬顶 maxPosition = ' + fmtFixed(minMaxPos, 0) + '</div>';
      } else {
        deltaSub = '<div class="kpi-sub">软限利用率 ' + deltaUtilPct.toFixed(1) + '%</div>';
      }

      let nonZeroPos = 0;
      for (const c of cs) { if (Math.abs(Number(c.position) || 0) > 0.001) nonZeroPos++; }

      let basisChip = "";
      if (e.close_basis_valid) {
        basisChip = '<span class="chip ok" title="preclose 与 pos_bod 锚均有效">日亏锚: 正常</span>';
      } else {
        let realMiss = 0;
        for (const c of cs) { if (!c.close_basis_ok && !basisAwaitingFirstTick(c)) realMiss++; }
        basisChip = realMiss > 0
          ? '<span class="chip warn" title="有行情后仍缺 preclose 或 pos_bod 锚">日亏锚: 缺失(' + realMiss + ')</span>'
          : '<span class="chip muted" title="尚未收到有效价格行情，preclose 随首拍下发">日亏锚: 待首拍</span>';
      }

      const coStr = e.closeout_str || "-";
      let coChipCls = "chip muted";
      if (snap.closeout_failed_final || e.closeout_failed_final || coStr === "FAILED" || coStr === "FAILED_FINAL") coChipCls = "chip err";
      else if (coStr === "COMPLETED") coChipCls = "chip info";
      else if (coStr !== "IDLE") coChipCls = "chip info";

      const ps = s.param_state || null;
      let hpChip = '<span class="chip muted">热参状态未接入</span>';
      let riskLockChip = '<span class="chip muted" title="allowRiskHotUpdate=false：max_delta 等敞口参数禁止热调">敞口热参锁: 关</span>';
      if (ps) {
        if (typeof ps.version === "number") {
          const okPers = (ps.persisted !== false) && (Number(ps.persisted_version) === Number(ps.version));
          hpChip = '<span class="chip ' + (okPers ? "ok" : "warn") + '" title="内存版本 v' + esc(ps.version) + ' / 落盘版本 ' + esc(ps.persisted_version) + '">热参 v' + esc(ps.version) + (okPers ? " · 已落盘" : " · 待落盘") + '</span>';
        }
        riskLockChip = ps.allow_risk
          ? '<span class="chip warn" title="allowRiskHotUpdate=true：允许热调 max_delta 等敞口敏感参数">敞口热参锁: 开</span>'
          : '<span class="chip muted" title="allowRiskHotUpdate=false：max_delta / contract_max_delta 禁止运行期热调">敞口热参锁: 关</span>';
      }

      const feedChip = feedChipHtml(snap);
      const dropped = (snap.ui_health && snap.ui_health.evt_dropped) || 0;
      const openAttr = diagOpenMap[diagKey] ? " open" : "";

      return '<div class="scard ops-card">' +
        '<div class="ops-top">' +
          '<div class="ops-title">' + esc(s.label) + ' <span class="sid">' + esc(snap.sid) + ' · T' + esc(snap.tdate) + '</span></div>' +
          '<div class="ops-head-right">' +
            '<span class="phase-pill ' + stInfo.cls + '">' + esc(stInfo.text) + '</span>' +
            '<div class="ops-sub-note">' + esc(stInfo.sub) + '</div>' +
          '</div>' +
        '</div>' +
        '<div class="kpi-trio">' +
          '<div class="kpi-box loss">' +
            '<div class="lbl">日亏基准 PnL ' + basisBadge + '</div>' +
            '<div class="kpi-num ' + pnlCls(p.daily_pnl) + '">' + fmtFixed(p.daily_pnl, 0) + '</div>' +
            '<div class="bar-wrap"><div class="bar-fill ' + lossBarCls + '" style="width:' + lossUtilPct + '%"></div></div>' +
            '<div class="kpi-sub">限额 ' + fmtComma(p.max_loss) + ' · 占用 ' + lossUtilPct.toFixed(1) + '%</div>' +
          '</div>' +
          '<div class="kpi-box delta">' +
            '<div class="lbl">组合 Delta / 软限 max_delta</div>' +
            '<div class="kpi-num">' + fmtFixed(p.total_delta, 1) + ' <span class="kpi-unit">/ ' + fmtFixed(p.max_delta_soft, 0) + '</span></div>' +
            '<div class="bar-wrap"><div class="bar-fill ' + deltaBarCls + '" style="width:' + deltaUtilPct + '%"></div></div>' +
            deltaSub +
          '</div>' +
          '<div class="kpi-box accent">' +
            '<div class="lbl">名义总敞口 / 持仓合约</div>' +
            '<div class="kpi-num">' + fmtCompactMoney(p.gross_exposure) + '</div>' +
            '<div class="kpi-sub">持仓 ' + nonZeroPos + '/' + cs.length + ' 个 · 净Δ ' + fmtFixed(p.net_delta, 1) + '</div>' +
            '<div class="kpi-sub">浮盈 ' + fmtFixed(p.unrealized_pnl, 0) + '</div>' +
          '</div>' +
        '</div>' +
        '<div class="status-chips">' +
          feedChip + basisChip +
          '<span class="' + coChipCls + '">closeout: ' + esc(coStr) + '</span>' +
          hpChip + riskLockChip +
        '</div>' +
        '<details class="diag-details" data-diag-key="' + esc(diagKey) + '"' + openAttr + '><summary>诊断详情（引擎枚举 · 延迟 · 事件健康）</summary>' +
          '<div class="diag-body">' +
            '<span><span class="dk">phase/qphase</span>' + esc(e.phase_str) + ' / ' + esc(e.qphase_str) + '</span>' +
            '<span><span class="dk">backlog</span>L' + esc(e.backlog_level) + '</span>' +
            '<span><span class="dk">tick</span>' + esc(e.tick_count) + '</span>' +
            '<span><span class="dk">快照年龄</span>' + (age === null || age === undefined ? "-" : Math.round(age) + "ms") + '</span>' +
            '<span><span class="dk">锚定合约</span>' + esc(e.anchor_code || "-") + '</span>' +
            '<span><span class="dk">事件丢弃</span>' + esc(dropped) + '</span>' +
          '</div>' +
        '</details>' +
      '</div>';
  }

  function contractsRowsHtml(s) {
    const rows = [];
    if (!s.snapshot || !s.snapshot.contracts) return "";
    s.snapshot.contracts.forEach(function (c) {
      const ts = Number(c.tick_size) || 1;
      const widthT = (c.bid1 > 0 && c.ask1 > 0) ? ((c.ask1 - c.bid1) / ts).toFixed(1) : "-";
      const age = Number(c.md_age_ms);
      const hasPrice = Number(c.last_price) > 0;
      const lastHtml = hasPrice ? fmtNum(c.last_price) : '<span style="color:var(--muted)">—</span>';
      const bookSub = '<div class="c-sub">B ' + (Number(c.bid1) > 0 ? fmtNum(c.bid1) : "—") +
        ' · A ' + (Number(c.ask1) > 0 ? fmtNum(c.ask1) : "—") + (widthT !== "-" ? ' · ' + widthT + 't' : '') + '</div>';
      let ageHtml = '<span style="color:var(--muted)">休市/待拍</span>';
      if (hasPrice && isFinite(age) && age >= 0) {
        const col = age < 1500 ? "var(--green)" : (age < 5000 ? "var(--amber)" : "var(--red)");
        ageHtml = '<span style="color:' + col + '">' + (age < 10000 ? Math.round(age) + "ms" : (age / 1000).toFixed(1) + "s") + '</span>';
      }
      const awaitingBasis = basisAwaitingFirstTick(c);
      const precloseHtml = c.preclose > 0 ? fmtNum(c.preclose)
        : (awaitingBasis ? '<span style="color:var(--muted)">待首拍</span>' : '<span style="color:var(--amber)">0(缺失)</span>');
      const posDiff = Math.abs(Number(c.position) - Number(c.shadow_net)) > 1e-6;
      const marks = [];
      if (!c.close_basis_ok) marks.push(awaitingBasis ? '<span class="mark">待首拍昨收</span>' : '<span class="mark mark-warn">preclose缺</span>');
      if (c.shadow_stale) marks.push('<span class="mark mark-warn">shadow_stale</span>');
      if (!c.is_active) marks.push('<span class="mark">非活跃</span>');
      if (posDiff) marks.push('<span class="mark mark-warn">双账差</span>');
      if (marks.length === 0) marks.push('<span class="mark mark-ok">正常</span>');

      rows.push("<tr>" +
        "<td style='font-weight:600'>" + esc(s.label) + "</td>" +
        "<td>" + marks.join("") + "</td>" +
        "<td class='c-code'>" + esc(c.code) + "</td>" +
        "<td><div class='book-main'>" + lastHtml + "</div>" + bookSub + "</td>" +
        "<td class='num'>" + precloseHtml + "</td>" +
        "<td>" + ageHtml + "</td>" +
        "<td class='num'><div style='font-weight:600'>" + fmtFixed(c.position, 0) + "</div><div class='c-sub'>影子 " + fmtFixed(c.shadow_net, 0) + "</div></td>" +
        "<td class='num'>" + fmtFixed(c.pos_bod, 0) + "<span class='c-sub' style='margin-left:4px'>/ 上限" + fmtFixed(c.max_position, 0) + "</span></td>" +
        "<td class='num " + pnlCls(c.daily_pnl) + "'>" + fmtFixed(c.daily_pnl, 0) + "</td>" +
        "<td class='num'>" + fmtNum(c.base_spread) + "<div class='src-line'>" + srcBadge(c.base_spread_src) + "</div></td>" +
        "<td class='num'>" + fmtNum(c.base_qty) + "<div class='src-line'>" + srcBadge(c.base_qty_src) + "</div></td>" +
      "</tr>");
    });
    return rows.join("");
  }

  function renderContracts(st) {
    const sel = resolveSelectedStrategy(st);
    if (!sel) {
      $("detail-title").textContent = "下钻详情";
      $("detail-card").innerHTML = '<div class="empty">无策略可展示</div>';
      $("contracts-body").innerHTML = '<tr><td colspan="11" class="empty">无合约数据</td></tr>';
      return;
    }
    $("detail-title").textContent = "下钻详情 · " + (sel.label || "") + "（" + strategyKeyOf(sel) + "）";
    $("detail-card").innerHTML = strategyCardHtml(sel, "detail_" + strategyKeyOf(sel));
    const rows = contractsRowsHtml(sel);
    $("contracts-body").innerHTML = rows || '<tr><td colspan="11" class="empty">该策略暂无合约快照</td></tr>';
    const allCnt = (st.strategies || []).length;
    if ($("detail-prev")) $("detail-prev").disabled = (allCnt <= 1);
    if ($("detail-next")) $("detail-next").disabled = (allCnt <= 1);
  }

  function renderWatchdogAlerts(st) {
    const merged = collectWatchdogMerged(st, !!showOptionAlerts);
    $("wd-count").textContent = merged.length ? ("显示最近 " + Math.min(merged.length, 50) + " 条 / 当前可见共 " + merged.length + " 条") : "";
    const now = Date.now();
    const recent = merged.filter(function (x) { return x.ts && now - x.ts < 10 * 60 * 1000; });
    const recentDanger = recent.filter(function (x) { return x.danger; });
    if (recentDanger.length) {
      $("wd-top-alert").innerHTML = '<div class="alert-bar red" style="margin:8px 14px 0">⛔ 最近 10 分钟内有 ' +
        recentDanger.length + ' 条终态失败/严重告警（含 CLOSEOUT_FAILED_FINAL 风险项），最新：' + esc(recentDanger[0].text) + '</div>';
    } else {
      $("wd-top-alert").innerHTML = recent.length
        ? '<div class="alert-bar amber" style="margin:8px 14px 0">⚠ 最近 10 分钟内有 ' + recent.length + ' 条巡检/风控告警，最新：' + esc(recent[0].text) + '</div>'
        : "";
    }
    $("wd-alerts-body").innerHTML = merged.length ? merged.slice(0, 50).map(function (x) {
      const srcTag = '<span class="src-badge">' + esc(x.source || "external") + "</span>";
      const projTag = (x.project && x.project !== "futu")
        ? '<span class="src-badge" style="color:var(--amber)">' + esc(x.project) + "</span>" : "";
      const sidTxt = x.sid ? '<div class="hint" style="font-size:11px">' + esc(x.sid) + "</div>" : "";
      const kindHint = x.kind === "bridge"
        ? '<div class="hint" style="font-size:11px">桥风控事件 · ' + esc(x.typeLabel || "risk_alert") + '</div>' : "";
      const rowCls = x.danger ? ' class="wd-row-danger"' : "";
      const msgStyle = x.danger ? "font-family:var(--mono);font-size:12px;color:var(--red);font-weight:700"
                                : "font-family:var(--mono);font-size:12px";
      return "<tr" + rowCls + "><td>" + esc(hhmmss(x.ts)) + "</td><td>" + srcTag + projTag + kindHint + sidTxt +
        "</td><td style='" + msgStyle + "'>" + esc(x.text) + "</td></tr>";
    }).join("") : '<tr><td colspan="3" class="empty">暂无告警（含桥 risk_alert 与本地 /wd/alert 看门狗告警；默认仅显示期货来源）</td></tr>';
  }

  function renderEvents(st) {
    const evtTypes = { trade: "成交", phase_change: "相位", halt_change: "停机", closeout: "收盘", backlog: "积压", basis_change: "日亏锚", risk_alert: "风控告警" };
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
      const et = e.etype || e.type || "";
      const dangerTxt = et === "risk_alert" || isFinalCloseoutText(e.text);
      return "<tr>" +
        "<td>" + hhmmss(e.ts) + "</td>" +
        "<td>" + esc(e.label) + "</td>" +
        "<td><span class='etype etype-" + esc(et) + "'>" + esc(evtTypes[et] || et) + "</span></td>" +
        "<td>" + esc(e.code || "-") + "</td>" +
        "<td style='font-family:inherit" + (dangerTxt ? ";color:var(--red);font-weight:700" : "") + "'>" + esc(e.text || "") + "</td>" +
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
    renderEvents(lastState);
    renderWatchdogAlerts(lastState);
    renderHpHeaderBar();
    if (activeView === "hotparam") renderHotParamAll(false);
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
    const b = e.target.closest("button[data-s]");
    if (!b) return;
    stratFilter = b.getAttribute("data-s") || "ALL";
    if (lastState) renderAll();
  });
  $("fleet-summary").addEventListener("click", function (e) {
    const c = e.target.closest("[data-fstat]");
    if (!c) return;
    const k = c.getAttribute("data-fstat") || "ALL";
    stratFilter = (stratFilter === k && k !== "ALL") ? "ALL" : k;
    if (lastState) renderAll();
  });
  $("matrix-panel").addEventListener("click", function (e) {
    const row = e.target.closest("[data-select-sid]");
    if (!row) return;
    selectedStrategyKey = row.getAttribute("data-select-sid") || "";
    if (lastState) {
      renderCards(lastState);
      renderContracts(lastState);
    }
  });
  $("matrix-search").addEventListener("input", function (e) {
    matrixQuery = (e.target.value || "").trim();
    if (lastState) {
      renderCards(lastState);
      renderContracts(lastState);
    }
  });
  $("matrix-jump-select").addEventListener("change", function (e) {
    const v = e.target.value || "";
    stratFilter = v ? v : "ALL";
    if (lastState) renderAll();
  });
  $("detail-prev").addEventListener("click", function () { stepDetailStrategy(-1); });
  $("detail-next").addEventListener("click", function () { stepDetailStrategy(1); });
  document.addEventListener("toggle", function (e) {
    const t = e.target;
    if (t && t.getAttribute && t.getAttribute("data-diag-key")) {
      diagOpenMap[t.getAttribute("data-diag-key")] = !!t.open;
    }
  }, true);
  $("evt-type-filter").addEventListener("change", function (e) {
    evtTypeFilter = e.target.value;
    if (lastState) renderEvents(lastState);
  });
  $("evt-strategy-filter").addEventListener("change", function (e) {
    evtLabelFilter = e.target.value;
    if (lastState) renderEvents(lastState);
  });
  const wdOptChk = $("wd-show-option");
  if (wdOptChk) {
    wdOptChk.addEventListener("change", function (e) {
      showOptionAlerts = !!e.target.checked;
      if (lastState) renderWatchdogAlerts(lastState);
    });
  }

  // ==================== 热参工作台模块 ====================
  const BAD_NUM = "\u0000BADNUM";
  let activeView = "monitor";
  let hpLabel = null;
  let hpSelectedSid = null;
  let hpLastFocusFixedAt = 0;
  let hpLastFocusPcAt = 0;
  let hpActionBusy = false;
  let hpFixedDraft = {};   // key -> 用户输入字符串（防 1Hz WS 覆盖正在编辑的内容）
  let hpPcDraft = {};      // "base_spread.CZCE.MA701" -> 用户输入字符串
  let hpUnlocked = false;
  let hpAutoTried = false;
  let hpAuditItems = [];
  let hpLastAuditFetch = 0;
  let hpLastPresetFetch = 0;
  const hpLagSince = {};
  let modalResolver = null;
  let hpModalPreviewOnly = false;

  const HP_GROUP_ORDER = ["报价基础", "报价保护与粘性", "信号权重", "GLFT 波动模型", "敞口软限"];

  function showToast(msg, isErr) {
    const el = $("hp-toast");
    if (!el) return;
    el.textContent = msg;
    el.className = "hp-toast " + (isErr ? "hp-toast-err" : "hp-toast-ok");
    el.style.display = "block";
    clearTimeout(el._timer);
    el._timer = setTimeout(function () { el.style.display = "none"; }, isErr ? 8000 : 4500);
  }

  async function hpApi(path, method, body) {
    const headers = {};
    const m = method || "GET";
    if (m !== "GET") {
      headers["Content-Type"] = "application/json";
      const tok = $("hp-ctrl-token").value || sessionStorage.getItem("wtfutu_ctrl_tok") || "";
      if (tok) headers["X-WT-Control-Token"] = tok;
    }
    try {
      const r = await fetch(new URL(path, document.baseURI).toString(), {
        method: m,
        credentials: "same-origin",
        headers: headers,
        body: body ? JSON.stringify(body) : undefined
      });
      let data = null;
      try { data = await r.json(); } catch (e) {
        return { ok: false, code: "http_" + r.status, message: "HTTP " + r.status + "（响应非 JSON，检查网络/反代）" };
      }
      if (data && data.ok === undefined && data.detail) {
        return { ok: false, code: "http_" + r.status, message: String(data.detail) };
      }
      return data || { ok: false, code: "empty", message: "空响应" };
    } catch (e) {
      return { ok: false, code: "net_error", message: "网络请求失败: " + (e && e.message ? e.message : e) };
    }
  }

  function hpStrategySid(x) {
    if (!x) return null;
    return (x.param_state && x.param_state.sid) || (x.snapshot && x.snapshot.sid) || x.sid || null;
  }

  function hpTargetRef(x) {
    return hpStrategySid(x) || x.sid || x.label; // 优先把唯一 sid 传给后端定位，彻底防 label 重排误写
  }

  function hpSelectedStrategy() {
    if (!lastState || !lastState.strategies || !lastState.strategies.length) return null;
    const arr = lastState.strategies;
    let s = null;
    if (hpSelectedSid) {
      s = arr.find(function (x) { return hpStrategySid(x) === hpSelectedSid || x.sid === hpSelectedSid; }) || null;
    } else if (hpLabel) {
      s = arr.find(function (x) { return x.label === hpLabel; }) || null;
    }
    if (!s) {
      const hadExplicit = !!(hpSelectedSid || hpLabel);
      const ma = arr.find(function (x) { return x.label === "MA"; });
      s = ma || arr[0];
      hpSelectedSid = hpStrategySid(s);
      hpLabel = s.label;
      hpFixedDraft = {}; hpPcDraft = {}; hpAuditItems = [];
      if (hadExplicit && activeView === "hotparam") {
        showToast("原选中策略已下线或移除，已切换为 " + s.label + "（" + hpTargetRef(s) + "）", false);
      }
    } else {
      hpLabel = s.label;
    }
    return s;
  }

  function setView(v) {
    activeView = v;
    $("view-monitor").style.display = v === "monitor" ? "" : "none";
    $("view-hotparam").style.display = v === "hotparam" ? "" : "none";
    $("tab-monitor").className = "fbtn" + (v === "monitor" ? " active" : "");
    $("tab-hp").className = "fbtn" + (v === "hotparam" ? " active" : "");
    if (v === "hotparam") {
      hpAutoTryUnlock();
      loadAudit(true);
      loadPresets(true);
      renderHotParamAll(true);
    }
  }

  function hpCtrlToken() {
    return $("hp-ctrl-token").value || sessionStorage.getItem("wtfutu_ctrl_tok") || "";
  }

  function hpActor() {
    const a = ($("hp-actor").value || "").trim();
    return a || "web";
  }

  async function tryUnlock(silent) {
    const tok = hpCtrlToken();
    if (!tok) {
      if (!silent) showToast("请先输入写口令再解锁", true);
      return false;
    }
    const res = await hpApi("api/params/verify", "POST", {});
    if (res && res.ok) {
      hpUnlocked = true;
      try { sessionStorage.setItem("wtfutu_ctrl_tok", tok); } catch (e) {}
      $("hp-unlock-state").textContent = "已解锁 ✓";
      $("hp-unlock-state").style.color = "var(--green)";
      if (!silent) showToast("写口令验证通过，热参工作台已解锁", false);
      return true;
    }
    hpUnlocked = false;
    $("hp-unlock-state").textContent = "解锁失败";
    $("hp-unlock-state").style.color = "var(--red)";
    if (!silent) showToast("解锁失败: " + ((res && (res.message || res.detail)) || "口令错误或服务器未配置写口令"), true);
    return false;
  }

  function hpAutoTryUnlock() {
    if (hpAutoTried || hpUnlocked) return;
    hpAutoTried = true;
    let saved = "";
    try { saved = sessionStorage.getItem("wtfutu_ctrl_tok") || ""; } catch (e) {}
    if (saved) {
      $("hp-ctrl-token").value = saved;
      tryUnlock(true);
    }
  }

  function renderHpHeaderBar() {
    // 仅顶栏标签由 renderHeader 更新；避免非热参页做多余 DOM 操作
  }

  function fmtDiffText(items) {
    if (!items || !items.length) return "-";
    const parts = [];
    for (let i = 0; i < Math.min(items.length, 3); ++i) {
      const d = items[i];
      const k = d.key || d.param || "?";
      parts.push(k + ": " + fmtNum(d.old, 4) + "→" + fmtNum(d.new, 4));
    }
    return parts.join("; ") + (items.length > 3 ? " 等 " + items.length + " 项" : "");
  }

  function actionLabel(a) {
    const m = {
      set_params: "设置参数", reset_to_base: "恢复基线", undo_last: "撤销上一批",
      restore_state: "状态回滚/恢复", init: "启动初始化"
    };
    return m[a] || (a || "-");
  }

  async function loadAudit(force) {
    const now = Date.now();
    if (!force && now - hpLastAuditFetch < 5000) return;
    hpLastAuditFetch = now;
    const s = hpSelectedStrategy();
    if (!s) return;
    const lb = s.label;
    const ref = hpTargetRef(s);
    const res = await hpApi("api/params/audit?label=" + encodeURIComponent(ref) + "&limit=50", "GET");
    // 防切换策略期间返回串台
    const cur = hpSelectedStrategy();
    if (!cur || cur.label !== lb) return;
    if (res && res.ok) {
      hpAuditItems = res.items || [];
      renderHpAudit();
    } else if (force) {
      $("hp-audit-hint").textContent = "（" + ((res && res.message) || "读取失败") + "）";
    }
  }

  function renderHpAudit() {
    const tbody = $("hp-audit-body");
    if (!tbody) return;
    $("hp-audit-hint").textContent = hpAuditItems.length ? ("共显示最近 " + hpAuditItems.length + " 条（来自策略后台落盘 audit.jsonl）") : "（暂无记录）";
    if (!hpAuditItems.length) {
      tbody.innerHTML = '<tr><td colspan="8" class="empty">暂无审计记录</td></tr>';
      return;
    }
    tbody.innerHTML = hpAuditItems.map(function (it, idx) {
      const ver = it.version || 0;
      const canRb = ver >= 1 && it.action !== "init";
      return "<tr>" +
        "<td class='num'>v" + esc(ver) + "</td>" +
        "<td>" + esc(hhmmss(it.ts)) + "</td>" +
        "<td>" + esc(actionLabel(it.action)) + "</td>" +
        "<td>" + esc(it.by || "") + "</td>" +
        "<td>" + esc(it.actor || "") + "</td>" +
        "<td title='" + esc(it.reason || "") + "'>" + esc((it.reason || "").slice(0, 40)) + "</td>" +
        "<td>" + esc(fmtDiffText(it.diff)) + "</td>" +
        "<td>" + (canRb ? '<button class="fbtn btn-xs" data-rb-ver="' + esc(ver) + '" type="button">恢复到此版本</button>' : '<span class="hint">初始态</span>') + "</td>" +
      "</tr>";
    }).join("");
  }

  async function loadPresets(force) {
    const now = Date.now();
    if (!force && now - hpLastPresetFetch < 10000) return;
    hpLastPresetFetch = now;
    const s = hpSelectedStrategy();
    if (!s) return;
    const lb = s.label;
    const ref = hpTargetRef(s);
    const res = await hpApi("api/params/presets?label=" + encodeURIComponent(ref), "GET");
    const cur = hpSelectedStrategy();
    if (!cur || cur.label !== lb) return; // 切品种后慢响应不覆盖新策略下拉
    const sel = $("hp-preset-select");
    if (!sel) return;
    const prev = sel.value;
    if (res && res.ok && Array.isArray(res.items)) {
      if (!res.items.length) {
        sel.innerHTML = '<option value="">（presets/ 下暂无 yaml 套参）</option>';
      } else {
        sel.innerHTML = res.items.map(function (it) {
          const tag = it.scope === "common" ? "" : (" [" + it.scope + "]");
          return '<option value="' + esc(it.name) + '">' + esc(it.name + tag) + "</option>";
        }).join("");
        if (prev && res.items.some(function (it) { return it.name === prev; })) sel.value = prev;
      }
    }
  }

  function collectFixedValues() {
    const s = hpSelectedStrategy();
    const ps = s && s.param_state;
    if (!ps) return { values: {}, error: "无 param_state" };
    const specMap = {};
    (ps.params || []).forEach(function (it) { specMap[it.key] = it; });
    const values = {};
    const keys = Object.keys(hpFixedDraft);
    for (const k of keys) {
      const raw = String(hpFixedDraft[k]).trim();
      if (hpFixedDraft[k] === BAD_NUM) return { values: {}, error: "参数 " + k + " 的数字格式无效或不完整（请重新输入完整数字，或清空该输入框）" };
      if (raw === "") return { values: {}, error: "参数 " + k + " 输入为空（不想修改请清空输入框）" };
      const v = Number(raw);
      if (!isFinite(v)) return { values: {}, error: "参数 " + k + " 不是有效数字: " + raw };
      const sp = specMap[k];
      if (sp && (v < sp.lo || v > sp.hi)) {
        return { values: {}, error: "参数 " + k + "=" + v + " 超出允许范围 [" + sp.lo + ", " + sp.hi + "]" };
      }
      if (k === "base_qty" && (!Number.isInteger(v) || v < 1)) {
        return { values: {}, error: "参数 base_qty 必须为 >=1 的整数手（不支持小数手），当前输入: " + raw };
      }
      values[k] = v;
    }
    return { values: values, error: null };
  }

  function collectAllDraftValues() {
    const a = collectFixedValues();
    if (a.error) return a;
    const values = Object.assign({}, a.values);
    const s = hpSelectedStrategy();
    const ps = s && s.param_state;
    for (const k of Object.keys(hpPcDraft)) {
      const raw = String(hpPcDraft[k]).trim();
      if (raw === "") continue; // 合约覆盖留空表示本次不改该字段（清空覆盖请用「清除该合约覆盖」按钮）
      if (hpPcDraft[k] === BAD_NUM) return { values: {}, error: "合约覆盖参数 " + k + " 的数字格式无效/不完整" };
      const v = Number(raw);
      if (!isFinite(v) || v <= 0) return { values: {}, error: "合约覆盖参数 " + k + " 必须是 >0 的有效数字: " + raw };
      if (k.indexOf("base_qty.") === 0 && (!Number.isInteger(v) || v < 1)) {
        return { values: {}, error: "合约覆盖参数 " + k + " 必须为 >=1 的整数手（不支持小数手），当前输入: " + raw };
      }
      values[k] = v;
    }
    return { values: values, error: null };
  }

  function countDraftDirty() {
    return Object.keys(hpFixedDraft).length + Object.keys(hpPcDraft).length;
  }

  function clearDraft() {
    hpFixedDraft = {};
    hpPcDraft = {};
    renderHpTables();
  }

  function openConfirmModal(opts) {
    // opts: { title, dryRes, defaultReason, note, allowZeroDiff, sid }
    if (modalResolver) return Promise.resolve(null);
    return new Promise(function (resolve) {
      modalResolver = resolve;
      hpModalPreviewOnly = !!opts.previewOnly;
      const dry = opts.dryRes || {};
      $("hp-modal-title").textContent = opts.title || "确认执行热参变更";
      const verStr = dry.version !== undefined ? ("当前策略版本 v" + dry.version) : "";
      const diffTotal = (dry.diff_total !== undefined) ? dry.diff_total : ((dry.diff || []).length);
      $("hp-modal-meta").textContent = (opts.sid ? ("目标 sid: " + opts.sid + " · ") : "") + verStr + " · 变更键数 " + diffTotal + " 项 · 预览于 " + hhmmss(Date.now());
      const warns = dry.warnings || [];
      $("hp-modal-warns").innerHTML = warns.map(function (w) {
        return '<div class="alert-bar amber">⚠ 量纲/交叉复查提示（非硬拒）：' + esc(w) + "</div>";
      }).join("");

      const hasChange = (dry.changed !== undefined && dry.changed !== null) ? !!dry.changed : (Number(diffTotal) !== 0);
      $("hp-modal-note").textContent = opts.note || (!hasChange ? "预览结果：与当前状态一致（无参数变化）。" : "");

      const diffArr = dry.diff || [];
      $("hp-modal-diff-body").innerHTML = diffArr.length ? diffArr.map(function (d) {
        return "<tr><td style='color:var(--accent)'>" + esc(d.full_key || d.key) + "</td>" +
          "<td class='num'>" + fmtNum(d.old, 6) + "</td>" +
          "<td class='num' style='color:var(--green)'>" + fmtNum(d.new, 6) + "</td></tr>";
      }).join("") : '<tr><td colspan="3" class="empty">无值变化（或 dry-run 未返回逐项 diff）</td></tr>';

      $("hp-modal-actor").value = ($("hp-actor").value || "").trim() || "web";
      let defR = opts.defaultReason || "";
      if (!defR) defR = ($("hp-reason").value || "").trim();
      if (!defR) defR = opts.fallbackReason || "UI 热参工作台调参";
      $("hp-modal-reason").value = defR;
      $("hp-modal-reason-err").style.display = "none";

      const okBtn = $("hp-modal-ok");
      if (hpModalPreviewOnly) {
        okBtn.disabled = false;
        okBtn.textContent = "关闭预览（未修改任何参数）";
      } else {
        okBtn.disabled = (!opts.allowZeroDiff && !hasChange);
        if (okBtn.disabled) okBtn.textContent = "无参数变更，无需执行";
        else okBtn.textContent = "确认执行（原子一批生效）";
      }

      $("hp-modal-mask").style.display = "flex";
      setTimeout(function () { $("hp-modal-reason").focus(); }, 50);
    });
  }

  function closeModal(val) {
    $("hp-modal-mask").style.display = "none";
    const r = modalResolver;
    modalResolver = null;
    if (r) r(val);
  }

  // 正式命令携带预览 version 作为 ref_version（供 C++ 执行器做乐观 CAS，防止预览后他人改参被覆盖）
  function withRefVersion(bodyObj, dry, refVersion) {
    const v = Number(refVersion);
    if (!dry && v > 0 && isFinite(v)) bodyObj.ref_version = Math.floor(v);
    return bodyObj;
  }

  async function refreshParamStateAfterConflict(targetRef) {
    try {
      const res = await hpApi("api/params/refresh", "POST", { label: targetRef });
      if (res && res.ok && res.param_state && lastState) {
        const target = (lastState.strategies || []).find(function (x) {
          return hpTargetRef(x) === targetRef || x.label === targetRef || hpStrategySid(x) === targetRef;
        });
        if (target) target.param_state = res.param_state;
        renderHotParamAll(false);
      } else if (lastState) {
        renderHotParamAll(false);
      }
      loadAudit(true);
    } catch (e) { /* 拉取失败不影响错误提示 */ }
  }

  // 通用：dry-run 预览 -> 弹窗确认 old→new 与 reason -> 正式执行
  async function runWithPreview(opts) {
    if (hpActionBusy) { showToast("已有预览/确认流程正在进行，请先处理或关闭当前弹窗", true); return; }
    hpActionBusy = true;
    try {
      const selS = hpSelectedStrategy();
      const targetSid = selS ? (hpStrategySid(selS) || selS.sid || "") : "";
      const targetRef = selS ? hpTargetRef(selS) : targetSid;
      // opts: { title, note, defaultReason, fallbackReason, send: async (dryRun, reason, actor, refVersion) => res, onSuccess }
      const actor = ($("hp-actor").value || "").trim() || "web";
      const defaultReason = opts.defaultReason || ($("hp-reason").value || "").trim() || opts.fallbackReason || "UI 调参";
      const dry = await opts.send(true, defaultReason || "(dry-run)", actor, 0);
      if (!dry || !dry.ok) {
        if (dry && (dry.code === "bad_control_token" || dry._httpStatus === 403)) hpUnlocked = false;
        showToast("预览未通过 [" + ((dry && dry.code) || "?") + "] " + ((dry && (dry.message || dry.detail)) || "失败"), true);
        return;
      }
      const previewVersion = (dry.version !== undefined && dry.version !== null) ? Number(dry.version) : 0;
      const conf = await openConfirmModal({
        title: opts.title, dryRes: dry, defaultReason: defaultReason, sid: targetSid,
        note: opts.note, allowZeroDiff: opts.allowZeroDiff
      });
      if (!conf) return;
      const res = await opts.send(false, conf.reason, conf.actor, previewVersion);
      if (res && res.ok) {
        if (!opts.keepDraft) { hpFixedDraft = {}; hpPcDraft = {}; }
        const applyUs = (res.apply_us !== undefined && res.apply_us !== null) ? (" · 锁内耗时 " + Number(res.apply_us).toFixed(1) + "µs") : "";
        const chgNote = (res.changed === false && !res.dry_run) ? "（值无变化，幂等跳过）" : ("（变更 " + (res.diff_total || 0) + " 项）");
        showToast("已生效 v" + res.version + chgNote + applyUs, false);
        if (lastState) renderHotParamAll(true);
        loadAudit(true);
        if (opts.onSuccess) opts.onSuccess(res);
      } else if (res && res.code === "version_conflict") {
        showToast("参数已被其它入口修改（版本冲突），请重新预览后再确认", true);
        // 自动重新拉取最新参数状态并刷新展示，绝不盲目重发旧值
        refreshParamStateAfterConflict(targetRef);
      } else {
        showToast("执行被拒绝 [" + ((res && res.code) || res && res._httpStatus || "?") + "] " + ((res && (res.message || res.detail)) || "失败"), true);
        loadAudit(true);
      }

    } finally {
      hpActionBusy = false;
    }
  }

  function hpCountOverrides(s) {
    const ps = s && s.param_state;
    if (!ps) return -1;
    let n = 0;
    (ps.params || []).forEach(function (it) { if (it.overridden) n++; });
    (ps.per_contract || []).forEach(function (pc) {
      if ((pc.base_spread || {}).overridden) n++;
      if ((pc.base_qty || {}).overridden) n++;
    });
    return n;
  }

  function switchHpStrategyObj(target) {
    if (!target) return;
    const ns = hpStrategySid(target);
    const nl = target.label;
    if (nl === hpLabel && ns === hpSelectedSid) return;
    hpSelectedSid = ns;
    hpLabel = nl;
    hpFixedDraft = {}; hpPcDraft = {}; hpAuditItems = [];
    renderHotParamAll(true);
    loadPresets(true);
  }

  function switchHpLabel(lb) {
    if (!lastState || !lb) return;
    const t = (lastState.strategies || []).find(function (x) { return x.label === lb; });
    if (t) switchHpStrategyObj(t);
  }

  function renderHpStatusAndUnlock() {
    const s = hpSelectedStrategy();
    const bar = $("hp-status-bar");
    const alerts = $("hp-alerts");
    if (!s) { bar.innerHTML = '<span class="pill">暂无策略</span>'; return; }

    // 策略选择按钮（动态按当前策略列表生成：品种数不限，附带状态点与覆盖项数）
    const arrAll = lastState.strategies || [];
    $("hp-strategy-filter").innerHTML = arrAll.map(function (x) {
      const ovN = hpCountOverrides(x);
      const ovBadge = ovN > 0 ? '<span class="ov-mini ov-has">' + ovN + "项覆盖</span>" : '<span class="ov-mini">基线</span>';
      return '<button class="fbtn hp-lbl-btn' + (s.label === x.label ? " active" : "") + '" data-hp-label="' + esc(x.label) + '" type="button">' +
        linkDot(x.status) + esc(x.label) + ovBadge + "</button>";
    }).join("");

    // 多品种总览横条（一眼看全部品种版本/落盘/覆盖规模，点卡片直接切换编辑目标；保持单策略原子批边界）
    const ovStrip = $("hp-overview-strip");
    if (ovStrip) {
      ovStrip.innerHTML = arrAll.map(function (x) {
        const ps0 = x.param_state;
        const ovN = hpCountOverrides(x);
        const verTxt = ps0 ? ("v" + ps0.version + " / 盘 v" + ps0.persisted_version) : ("桥 " + x.status);
        const ovTxt = ovN < 0 ? "参数状态未就绪" : (ovN === 0 ? "无显式覆盖" : ovN + " 项显式覆盖");
        const ovCls = ovN > 0 ? "ov-amber" : (ovN === 0 ? "ov-green" : "ov-gray");
        return '<div class="hp-ov-card' + (x === s ? " selected" : "") + '" data-hp-ov-label="' + esc(x.label) + '">' +
          '<div class="hp-ov-top"><span class="hp-ov-title">' + linkDot(x.status) + esc(x.label) + '</span><span class="hp-ov-sid">' + esc((x.snapshot && x.snapshot.sid) || (ps0 && ps0.sid) || "") + "</span></div>" +
          '<div class="hp-ov-meta">' + esc(verTxt) + '</div>' +
          '<div class="hp-ov-ov ' + ovCls + '">' + esc(ovTxt) + "</div>" +
        "</div>";
      }).join("");
    }

    const ps = s.param_state || null;
    const pills = [];
    if (ps) {
      if (ps.persisted_version >= ps.version) {
        delete hpLagSince[s.label];
        pills.push('<span class="pill" style="border-color:rgba(34,197,94,.5)"><span class="dot g"></span>策略 ' + esc(s.label) + ' · 版本 v' + ps.version + ' · 已落盘 v' + ps.persisted_version + '</span>');
      } else {
        const now = Date.now();
        if (!hpLagSince[s.label]) hpLagSince[s.label] = now;
        const lagMs = now - hpLagSince[s.label];
        const bad = lagMs > 2000;
        pills.push('<span class="pill"><span class="dot ' + (bad ? "r" : "a") + '"></span>策略 ' + esc(s.label) + ' · 版本 v' + ps.version +
          ' / 已落盘 v' + ps.persisted_version + (bad ? ' (落盘滞后 ' + Math.round(lagMs / 1000) + 's 告警!)' : ' (追赶中)') + '</span>');
      }
      pills.push('<span class="pill">锁内刷新耗时 last ' + fmtFixed(ps.last_apply_us, 1) + ' µs / max ' + fmtFixed(ps.max_apply_us, 1) + ' µs</span>');
      pills.push('<span class="pill">can_undo: ' + (ps.can_undo ? "是" : "否") + '</span>');
      const uBtn = $("hp-btn-undo");
      if (uBtn) {
        uBtn.textContent = ps.undo_is_redo ? "Redo 重做（恢复撤回前）" : "Undo 撤销上一批";
        uBtn.title = ps.undo_is_redo
          ? "上一批操作是撤销；再次点击将把参数恢复回撤回前的值（单级内存快照翻转）"
          : "单级内存回退：退回紧邻上一批正式变更；跨重启或更早历史请用下方版本回滚";
      }
      pills.push('<span class="pill">策略 controlEnabled: ' + (ps.control_enabled ? "true" : "false") + '</span>');
    } else {
      pills.push('<span class="pill"><span class="dot a"></span>尚未收到策略 param_state</span>');
    }
    bar.innerHTML = pills.join("");

    const al = [];
    if (s.status === "sid_mismatch" || s.sid_mismatch) {
      const mm2 = s.sid_mismatch || {};
      al.push('<div class="alert-bar red">⛔ 桥身份不匹配（期望 sid=' + esc(mm2.expected || "?") + '，实际=' + esc(mm2.actual || "?") + '）——已隔离显示且后端拒绝对它写热参，请修正 ui.port。</div>');
    } else if (s.status !== "connected") {
      al.push('<div class="alert-bar amber">⚠ 策略 ' + esc(s.label) + ' 桥链路状态为 ' + esc(s.status) + '（未连接时写请求不会执行）。</div>');
    }
    if (!ps) {
      al.push('<div class="alert-bar amber">⚠ 未收到 param_state 桥快照，暂不可写。</div>');
    } else if (!ps.control_enabled) {
      al.push('<div class="alert-bar amber">⚠ 策略 ' + esc(s.label) + ' 当前 params.hotparam.controlEnabled=false（或未通过桥下发）——本页可查看当前参数，写操作会被策略拒绝。</div>');
    }
    if (lastState && lastState.control_configured === false) {
      al.push('<div class="alert-bar red">⛔ 中间件服务器未配置 WTFUTU_CONTROL_TOKEN，写接口按 fail-closed 拒绝；请运维在 futu_ui.env 配置写口令并重启 futu-ui 中间件。</div>');
    }
    alerts.innerHTML = al.join("");
  }

  function renderHpTables() {
    const s = hpSelectedStrategy();
    const ps = s && s.param_state;
    const fbody = $("hp-params-body");
    const pbody = $("hp-pc-body");
    if (!ps) {
      fbody.innerHTML = '<tr><td colspan="7" class="empty">暂无策略热参状态</td></tr>';
      pbody.innerHTML = '<tr><td colspan="7" class="empty">暂无合约参数</td></tr>';
      return;
    }

    // 用户正在输入框里编辑/聚焦时，不重建 tbody（防 1Hz WS 抢焦点/光标跳动）；未聚焦输入框正常刷新显示
    const activeEl = document.activeElement;
    const nowMsR = Date.now();
    const editingFixed = (activeEl && fbody.contains(activeEl)) || (nowMsR - hpLastFocusFixedAt < 1200);
    const editingPc = (activeEl && pbody.contains(activeEl)) || (nowMsR - hpLastFocusPcAt < 1200);

    const items = ps.params || [];
    const specMap = {};
    items.forEach(function (it) { specMap[it.key] = it; });

    if (!editingFixed) {
      const groups = [];
      HP_GROUP_ORDER.forEach(function (g) { groups.push(g); });
      items.forEach(function (it) {
        const g = it.group || "其他";
        if (groups.indexOf(g) < 0) groups.push(g);
      });
      const rows = [];
      groups.forEach(function (g) {
        const gItems = items.filter(function (it) { return (it.group || "其他") === g; });
        if (!gItems.length) return;
        rows.push('<tr class="group-row"><td colspan="7">' + esc(g) + "</td></tr>");
        gItems.forEach(function (it) {
          const k = it.key;
          const inDraft = Object.prototype.hasOwnProperty.call(hpFixedDraft, k);
          const draftVal = inDraft ? hpFixedDraft[k] : ""; // 留空=不修改，填了=本批提交
          const numVal = Number(draftVal);
          const outRange = (draftVal === BAD_NUM) || (draftVal !== "" && (!isFinite(numVal) || numVal < it.lo || numVal > it.hi));
          const dirty = draftVal !== "";
          const diffBase = Math.abs(Number(it.value) - Number(it.base)) > 1e-12;
          let badge = '<span class="mark mark-ok">基线</span>';
          if (it.overridden) badge = '<span class="mark mark-warn">显式覆盖</span>';
          else if (diffBase) badge = '<span class="mark">值同基线外</span>';

          const riskLocked = it.risk_tier && !ps.allow_risk;
          const disabledAttr = riskLocked ? " disabled" : "";
          const lockBadge = riskLocked ? '<span class="mark mark-warn" title="risk_tier=1 敞口软限；需 allowRiskHotUpdate=true 才可热写">风控锁</span>' : "";
          const canReset = (it.overridden || diffBase) && !riskLocked;
          rows.push('<tr class="' + (dirty ? "row-dirty" : "") + '">' +
            "<td><span style='color:var(--accent)'>" + esc(k) + "</span>" + lockBadge + "</td>" +
            "<td class='num' style='font-weight:600'>" + fmtNum(it.value, 6) + "</td>" +
            "<td class='num'>" + fmtNum(it.base, 6) + "</td>" +
            "<td>" + badge + "</td>" +
            "<td><input type='number' step='any' placeholder='不修改（当前 " + esc(fmtNum(it.value, 6)) + "）' class='hp-input" + (outRange ? " inp-err" : "") + "' data-hp-fixed='" + esc(k) + "' value='" + esc(draftVal) + "'" + disabledAttr + " /></td>" +
            "<td class='hint'>" + esc(it.unit || "-") + " · [" + it.lo + ", " + it.hi + "]</td>" +
            "<td><button class='fbtn btn-xs' data-reset-fixed='" + esc(k) + "' type='button'" + (canReset ? "" : " disabled") + ">恢复基线</button></td>" +
          "</tr>");
        });
      });
      fbody.innerHTML = rows.join("");
    }

    if (!editingPc) {
      const pcs = ps.per_contract || [];
      pbody.innerHTML = pcs.length ? pcs.map(function (pc) {
        const code = pc.code;
        const bs = pc.base_spread || {};
        const bq = pc.base_qty || {};
        const kbs = "base_spread." + code;
        const kbq = "base_qty." + code;
        const bsDraft = Object.prototype.hasOwnProperty.call(hpPcDraft, kbs) ? hpPcDraft[kbs] : "";
        const bqDraft = Object.prototype.hasOwnProperty.call(hpPcDraft, kbq) ? hpPcDraft[kbq] : "";
        const anyOv = bs.overridden || bq.overridden;
        const dirty = (bsDraft !== "") || (bqDraft !== "");
        return '<tr class="' + (dirty ? "row-dirty" : "") + '">' +
          "<td style='color:var(--accent)'>" + esc(code) + "</td>" +
          "<td class='num'>" + fmtNum(bs.value, 6) + "<div class='hint'>清覆盖回落: " + fmtNum(bs.fallback, 4) + "</div></td>" +
          "<td><input type='number' step='any' class='hp-input' placeholder='不修改（当前 " + esc(bs.value) + "）' data-hp-pc='" + esc(kbs) + "' value='" + esc(bsDraft) + "' /></td>" +
          "<td class='num'>" + fmtNum(bq.value, 6) + "<div class='hint'>清覆盖回落: " + fmtNum(bq.fallback, 4) + "</div></td>" +
          "<td><input type='number' step='any' class='hp-input' placeholder='不修改（当前 " + esc(bq.value) + "）' data-hp-pc='" + esc(kbq) + "' value='" + esc(bqDraft) + "' /></td>" +
          "<td>" + (anyOv ? '<span class="mark mark-warn">有合约覆盖</span>' : '<span class="mark mark-ok">回落生效</span>') + "</td>" +
          "<td><button class='fbtn btn-xs' data-reset-pc='" + esc(code) + "' type='button'" + (anyOv ? "" : " disabled") + ">清除该合约覆盖</button></td>" +
        "</tr>";
      }).join("") : '<tr><td colspan="7" class="empty">无合约信息</td></tr>';
    }

    const dirtyN = countDraftDirty();
    $("hp-dirty-count").textContent = dirtyN > 0 ? ("待提交: " + dirtyN + " 项") : "";
  }

  function renderHotParamAll(force) {
    if (!lastState) return;
    renderHpStatusAndUnlock();
    renderHpTables();
    loadPresets(false);
    if (force) loadAudit(true);
  }

  // 工作台按钮与事件绑定（全部在初始化时绑定一次，使用事件委托抗 innerHTML 更新）
  $("tab-monitor").addEventListener("click", function () { setView("monitor"); });
  $("tab-hp").addEventListener("click", function () { setView("hotparam"); });
  $("hp-btn-unlock").addEventListener("click", function () { tryUnlock(false); });

  $("hp-actor").addEventListener("input", function () {
    try { localStorage.setItem("wtfutu_actor", $("hp-actor").value); } catch (e) {}
  });
  try {
    const savedActor = localStorage.getItem("wtfutu_actor");
    if (savedActor) $("hp-actor").value = savedActor;
  } catch (e) {}

  $("hp-params-body").addEventListener("focusin", function () { hpLastFocusFixedAt = Date.now(); });
  $("hp-pc-body").addEventListener("focusin", function () { hpLastFocusPcAt = Date.now(); });

  $("hp-strategy-filter").addEventListener("click", function (e) {
    const b = e.target.closest("button[data-hp-label]");
    if (!b || !lastState) return;
    const t = (lastState.strategies || []).find(function (x) { return x.label === b.getAttribute("data-hp-label"); });
    if (t) switchHpStrategyObj(t);
  });
  $("hp-overview-strip").addEventListener("click", function (e) {
    const card = e.target.closest("[data-hp-ov-label]");
    if (!card || !lastState) return;
    const t = (lastState.strategies || []).find(function (x) { return x.label === card.getAttribute("data-hp-ov-label"); });
    if (t) switchHpStrategyObj(t);
  });

  $("hp-params-body").addEventListener("input", function (e) {
    const inp = e.target;
    if (!inp || !inp.getAttribute) return;
    const k = inp.getAttribute("data-hp-fixed");
    if (!k) return;
    const badFmt = !!(inp.validity && inp.validity.badInput);
    if (badFmt) hpFixedDraft[k] = BAD_NUM;
    else if (inp.value.trim() === "") delete hpFixedDraft[k];
    else hpFixedDraft[k] = inp.value;
    const s = hpSelectedStrategy();
    const ps = s && s.param_state;
    const it = ps && (ps.params || []).find(function (x) { return x.key === k; });
    const numV = Number(inp.value);
    const hasContent = badFmt || inp.value.trim() !== "";
    const bad = badFmt || (hasContent && (!isFinite(numV) || (it && (numV < it.lo || numV > it.hi))));
    inp.classList.toggle("inp-err", bad);
    const tr = inp.closest("tr");
    if (tr) tr.classList.toggle("row-dirty", hasContent);
    $("hp-dirty-count").textContent = countDraftDirty() > 0 ? ("待提交: " + countDraftDirty() + " 项") : "";
  });

  $("hp-pc-body").addEventListener("input", function (e) {
    const inp = e.target;
    if (!inp || !inp.getAttribute) return;
    const k = inp.getAttribute("data-hp-pc");
    if (!k) return;
    const badFmt = !!(inp.validity && inp.validity.badInput);
    if (badFmt) hpPcDraft[k] = BAD_NUM;
    else if (inp.value.trim() === "") delete hpPcDraft[k];
    else hpPcDraft[k] = inp.value;
    inp.classList.toggle("inp-err", badFmt);
    const tr = inp.closest("tr");
    if (tr) {
      const pair = tr.querySelectorAll("[data-hp-pc]");
      let anyNonEmpty = false;
      pair.forEach(function (el) { if ((el.validity && el.validity.badInput) || el.value.trim() !== "") anyNonEmpty = true; });
      tr.classList.toggle("row-dirty", anyNonEmpty);
    }
    $("hp-dirty-count").textContent = countDraftDirty() > 0 ? ("待提交: " + countDraftDirty() + " 项") : "";
  });

  $("hp-params-body").addEventListener("click", function (e) {
    const b = e.target.closest("button[data-reset-fixed]");
    if (!b || b.disabled) return;
    const key = b.getAttribute("data-reset-fixed");
    const selS = hpSelectedStrategy();
    if (!selS) return;
    const targetRef = hpTargetRef(selS);
    runWithPreview({
      title: "恢复参数到静态基线: " + key,
      fallbackReason: "UI 单键恢复基线: " + key,
      note: "该键（仅该全局键）将回落 config/coordinator 静态基线值，并清除其显式覆盖标记；其它键不变。",
      send: function (dry, reason, actor, refVersion) {
        return hpApi("api/params/reset", "POST", withRefVersion({ label: targetRef, keys: [key], dry_run: dry, reason: reason, actor: actor }, dry, refVersion));
      }
    });
  });

  $("hp-pc-body").addEventListener("click", function (e) {
    const b = e.target.closest("button[data-reset-pc]");
    if (!b || b.disabled) return;
    const code = b.getAttribute("data-reset-pc");
    const selS = hpSelectedStrategy();
    if (!selS) return;
    const targetRef = hpTargetRef(selS);
    const keys = ["base_spread." + code, "base_qty." + code];
    runWithPreview({
      title: "清除合约覆盖: " + code,
      fallbackReason: "清除合约覆盖 " + code,
      note: "清除 " + code + " 的 base_spread/base_qty 合约覆盖，回落到静态合约配置或当前全局生效值；不影响其它合约与全局键。",
      send: function (dry, reason, actor, refVersion) {
        return hpApi("api/params/reset", "POST", withRefVersion({ label: targetRef, keys: keys, dry_run: dry, reason: reason, actor: actor }, dry, refVersion));
      }
    });
  });

  $("hp-btn-discard").addEventListener("click", clearDraft);

  $("hp-btn-preview").addEventListener("click", async function () {
    const s = hpSelectedStrategy();
    if (!s) return;
    const lb = s.label;
    const targetRef = hpTargetRef(s);
    const col = collectAllDraftValues();
    if (col.error) { showToast(col.error, true); return; }
    if (!Object.keys(col.values).length) { showToast("当前没有修改任何参数（先在输入框改动数值）", true); return; }
    const dry = await hpApi("api/params/set", "POST", {
      label: targetRef, values: col.values, dry_run: true, reason: "(dry-run 预览)", actor: ($("hp-actor").value || "web")
    });
    if (!dry || !dry.ok) {
      showToast("预览失败: " + ((dry && (dry.message || dry.code)) || "未知错误"), true);
      return;
    }
    await openConfirmModal({
      title: "预览变更（仅预览，关闭即不执行）",
      previewOnly: true,
      dryRes: dry,
      defaultReason: ($("hp-reason").value || "").trim() || "UI 批量调参",
      note: "这是纯预览：点「确认执行」才会正式生效，点「取消」不改任何参数。"
    });
  });

  $("hp-btn-apply").addEventListener("click", function () {
    const s = hpSelectedStrategy();
    if (!s) return;
    const lb = s.label;
    const targetRef = hpTargetRef(s);
    const col = collectAllDraftValues();
    if (col.error) { showToast(col.error, true); return; }
    if (!Object.keys(col.values).length) { showToast("当前没有修改任何参数（请先在输入框修改数值）", true); return; }
    runWithPreview({
      title: "提交批量热参变更（策略 " + lb + "）",
      note: "整批原子生效（同一执行器一次性试算+交叉校验+刷组件+回读校验）。若任一键越界或区间倒置，整批拒绝、零部分生效。",
      send: function (dry, reason, actor, refVersion) {
        return hpApi("api/params/set", "POST", withRefVersion({ label: targetRef, values: col.values, dry_run: dry, reason: reason, actor: actor }, dry, refVersion));
      }
    });
  });

  $("hp-btn-undo").addEventListener("click", function () {
    const s = hpSelectedStrategy();
    if (!s) return;
    const lb = s.label;
    const targetRef = hpTargetRef(s);
    runWithPreview({
      title: "Undo 撤销上一批正式变更（策略 " + lb + "）",
      note: "使用内存中保存的上一批状态快照恢复（不重新读取文件），也会产生一次新版本与新审计。",
      send: function (dry, reason, actor, refVersion) {
        return hpApi("api/params/undo", "POST", withRefVersion({ label: targetRef, dry_run: dry, reason: reason, actor: actor }, dry, refVersion));
      }
    });
  });

  $("hp-btn-reset-all").addEventListener("click", function () {
    const s = hpSelectedStrategy();
    if (!s) return;
    const lb = s.label;
    const targetRef = hpTargetRef(s);
    runWithPreview({
      title: "【重要】全部恢复静态基线（策略 " + lb + "）",
      note: "警告：将清除所有全局显式覆盖和所有 per-合约覆盖，全部 24 项回落 config/coordinator 静态基线（例如 max_delta 回到 config 静态值而非此前热参值）。",
      send: function (dry, reason, actor, refVersion) {
        return hpApi("api/params/reset", "POST", withRefVersion({ label: targetRef, keys: [], dry_run: dry, reason: reason, actor: actor }, dry, refVersion));
      }
    });
  });

  $("hp-btn-clear-pc").addEventListener("click", function () {
    const s = hpSelectedStrategy();
    if (!s || !s.param_state) return;
    const lb = s.label;
    const targetRef = hpTargetRef(s);
    const keys = [];
    (s.param_state.per_contract || []).forEach(function (pc) {
      if ((pc.base_spread || {}).overridden) keys.push("base_spread." + pc.code);
      if ((pc.base_qty || {}).overridden) keys.push("base_qty." + pc.code);
    });
    if (!keys.length) { showToast("当前没有任何合约级覆盖", false); return; }
    runWithPreview({
      title: "清除全部合约级覆盖（保留全局键设置）",
      note: "将清除以下合约覆盖键：" + keys.join(", ") + "。全局 base_spread/base_qty 等固定键不受影响。",
      send: function (dry, reason, actor, refVersion) {
        return hpApi("api/params/reset", "POST", withRefVersion({ label: targetRef, keys: keys, dry_run: dry, reason: reason, actor: actor }, dry, refVersion));
      }
    });
  });

  $("hp-btn-preset-reload").addEventListener("click", function () { loadPresets(true); });

  $("hp-btn-preset-apply").addEventListener("click", function () {
    const s = hpSelectedStrategy();
    const name = $("hp-preset-select").value;
    if (!s || !name) { showToast("请先选择可用套参（服务器 presets/ 目录）", true); return; }
    const lb = s.label;
    const targetRef = hpTargetRef(s);
    runWithPreview({
      title: "套用场景套参: " + name,
      fallbackReason: "preset:" + name,
      note: "套参文件被动读取一次并转成 set_params 批执行（仅修改套参文件里列出的键）。",
      send: function (dry, reason, actor, refVersion) {
        return hpApi("api/params/preset", "POST", withRefVersion({ label: targetRef, preset: name, dry_run: dry, reason: reason, actor: actor }, dry, refVersion));
      }
    });
  });

  $("hp-btn-export").addEventListener("click", async function () {
    const s = hpSelectedStrategy();
    if (!s) return;
    const res = await hpApi("api/params/export?label=" + encodeURIComponent(hpTargetRef(s)), "GET");
    if (!res || !res.ok) { showToast("导出失败: " + ((res && res.message) || ""), true); return; }
    const blob = new Blob([res.yaml], { type: "text/yaml;charset=utf-8" });
    const a = document.createElement("a");
    a.href = URL.createObjectURL(blob);
    a.download = res.filename || ("params_" + s.label + ".yaml");
    document.body.appendChild(a);
    a.click();
    setTimeout(function () { URL.revokeObjectURL(a.href); a.remove(); }, 500);
    showToast("已导出当前生效参数 YAML: " + a.download, false);
  });

  $("hp-btn-import").addEventListener("click", function () {
    $("hp-import-file").value = "";
    $("hp-import-file").click();
  });

  $("hp-import-file").addEventListener("change", function () {
    const f = $("hp-import-file").files && $("hp-import-file").files[0];
    if (!f) return;
    const s = hpSelectedStrategy();
    if (!s) return;
    const lb = s.label;
    const targetRef = hpTargetRef(s);
    const reader = new FileReader();
    reader.onload = function () {
      const content = String(reader.result || "");
      runWithPreview({
        title: "导入参数包文件: " + f.name,
        fallbackReason: "导入参数包 " + f.name,
        note: "文件只在本次请求被读取一次并转成 set_params 批，绝不启动文件监听。可先核对下方 old→new 差异再确认。",
        send: function (dry, reason, actor, refVersion) {
          return hpApi("api/params/import", "POST", withRefVersion({ label: targetRef, content: content, dry_run: dry, reason: reason, actor: actor }, dry, refVersion));
        }
      });
    };
    reader.readAsText(f, "utf-8");
  });

  $("hp-btn-audit-reload").addEventListener("click", function () { loadAudit(true); });

  $("hp-audit-body").addEventListener("click", function (e) {
    const b = e.target.closest("button[data-rb-ver]");
    if (!b) return;
    const ver = parseInt(b.getAttribute("data-rb-ver"), 10);
    if (!ver || ver < 1) return;
    const s = hpSelectedStrategy();
    if (!s) return;
    const lb = s.label;
    const targetRef = hpTargetRef(s);
    runWithPreview({
      title: "回滚恢复到版本 v" + ver + " 的参数状态（策略 " + lb + "）",
      fallbackReason: "回滚到 v" + ver + " 状态",
      allowZeroDiff: false,
      note: "从本地 history/v_" + ver + ".json 读取当时覆盖集合并全量原子替换当前覆盖集合（未列出的当前覆盖会清回静态基线）；执行后版本号递增（不会倒退版本号）。",
      send: function (dry, reason, actor, refVersion) {
        return hpApi("api/params/rollback", "POST", withRefVersion({ label: targetRef, version: ver, dry_run: dry, reason: reason, actor: actor }, dry, refVersion));
      }
    });
  });

  $("hp-modal-cancel").addEventListener("click", function () { closeModal(null); });
  $("hp-modal-mask").addEventListener("click", function (e) {
    if (e.target === $("hp-modal-mask")) closeModal(null);
  });
  $("hp-modal-ok").addEventListener("click", function () {
    if (hpModalPreviewOnly) { closeModal(null); return; }
    const reason = ($("hp-modal-reason").value || "").trim();
    if (!reason) {
      $("hp-modal-reason-err").style.display = "block";
      $("hp-modal-reason").focus();
      return;
    }
    closeModal({ actor: ($("hp-modal-actor").value || "").trim() || "web", reason: reason });
  });

  setInterval(function () {
    if (activeView === "hotparam" && lastState) {
      loadAudit(false);
      renderHpStatusAndUnlock(); // 更新 persisted 追赶滞后计时告警
    }
  }, 5000);

  startHttpPoll();
  connectWs();
})();
