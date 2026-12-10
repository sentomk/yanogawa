(() => {
  "use strict";

  const state = {
    tab: "runs",
    authRequired: true,
    authenticated: false,
    overview: null,
    memories: [],
    memFilter: "all",
    chatHistory: [],
  };

  const $ = (id) => document.getElementById(id);

  function esc(str) {
    return String(str == null ? "" : str)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function fmtTime(epoch) {
    if (!epoch) return "-";
    const d = new Date(Number(epoch) * 1000);
    return d.toISOString().replace("T", " ").slice(5, 16);
  }

  function fmtNum(n) {
    return Number(n || 0).toLocaleString("en-US");
  }

  function shortModel(name) {
    if (!name) return "-";
    const parts = String(name).split("/");
    return parts[parts.length - 1];
  }

  function setGlobalError(msg) {
    const el = $("global-err");
    if (!msg) {
      el.hidden = true;
      el.textContent = "";
    } else {
      el.hidden = false;
      el.textContent = msg;
    }
  }

  async function api(path, opts = {}) {
    const res = await fetch(path, {
      credentials: "same-origin",
      headers: {
        "Content-Type": "application/json",
        ...(opts.headers || {}),
      },
      ...opts,
    });
    const text = await res.text();
    let data = null;
    try {
      data = text ? JSON.parse(text) : {};
    } catch (_) {
      data = { error: text || "HTTP " + res.status };
    }
    if (!res.ok) {
      const err = new Error(data.error || "HTTP " + res.status);
      err.status = res.status;
      throw err;
    }
    return data;
  }

  function selectTab(tab) {
    const valid = ["runs", "memories", "review", "chat"];
    if (!valid.includes(tab)) tab = "runs";
    state.tab = tab;
    if (window.location.hash !== "#" + tab) {
      history.replaceState(null, "", "#" + tab);
    }
    document.querySelectorAll(".nav-btn").forEach((btn) => {
      btn.setAttribute("aria-selected", btn.dataset.tab === tab ? "true" : "false");
    });
    valid.forEach((t) => {
      const el = $("tab-" + t);
      if (el) el.hidden = t !== tab;
    });
    if (state.authenticated) {
      if (tab === "runs") loadOverview();
      if (tab === "memories") loadMemories();
    }
  }

  function statusText(status) {
    const s = String(status || "-");
    if (s === "completed" || s === "done" || s === "approve") {
      return '<span class="st st--ok">' + esc(s) + "</span>";
    }
    if (s === "failed" || s === "request_changes") {
      return '<span class="st st--bad">' + esc(s) + "</span>";
    }
    if (s === "running" || s === "processing" || s === "queued") {
      return '<span class="st st--accent">' + esc(s) + "</span>";
    }
    return '<span class="st st--muted">' + esc(s) + "</span>";
  }

  function renderOverview(data) {
    state.overview = data;
    const srv = data.server || {};
    const cnt = data.counts || {};

    $("stat-runs").textContent = fmtNum(cnt.runs_total);
    $("stat-memories").textContent = fmtNum(cnt.memories_active);
    $("stat-model").textContent = shortModel(srv.review_model) + " (" + (srv.workers || 0) + "w)";
    $("stat-tokens").textContent = cnt.tokens_total ? fmtNum(cnt.tokens_total) + " tokens" : "";

    // Merge locks: hidden completely when empty to reduce clutter
    const locks = data.locks || [];
    $("locks-section").hidden = locks.length === 0;
    if (locks.length > 0) {
      let html = '<div class="item-list">';
      for (const lk of locks) {
        html +=
          '<div class="item">' +
          '<div class="item-primary">' +
          '<span class="item-headline">' +
          esc(lk.repo) +
          " (" +
          esc(lk.base_branch) +
          ")</span>" +
          '<button class="link-btn link-btn--danger" type="button" data-release-repo="' +
          esc(lk.repo) +
          '" data-release-branch="' +
          esc(lk.base_branch) +
          '">release</button>' +
          "</div>" +
          '<div class="item-meta">' +
          "<span>PR #" +
          esc(lk.pr_number) +
          " · " +
          esc(String(lk.head_sha || "").slice(0, 8)) +
          "</span>" +
          "<span>expires " +
          fmtTime(lk.expires_at) +
          "</span>" +
          "</div>" +
          "</div>";
      }
      html += "</div>";
      $("locks-container").innerHTML = html;
    }

    // Runs list
    const runs = data.runs || [];
    if (runs.length === 0) {
      $("runs-container").innerHTML =
        '<p class="empty-state">No runs yet. Try a dry-run in Review or wait for a GitHub webhook.</p>';
    } else {
      let html = '<div class="item-list">';
      for (const r of runs) {
        const totalTok = (Number(r.input_tokens) || 0) + (Number(r.output_tokens) || 0);
        html +=
          '<div class="item">' +
          '<div class="item-primary">' +
          '<span class="item-headline">' +
          esc(r.repo) +
          "#" +
          esc(r.pr_number) +
          "</span>" +
          statusText(r.status) +
          "</div>" +
          '<div class="item-meta">' +
          "<span>" +
          esc(r.kind) +
          " · " +
          esc(String(r.head_sha || "").slice(0, 8)) +
          " · " +
          esc(shortModel(r.model)) +
          "</span>" +
          "<span>" +
          fmtNum(totalTok) +
          " tok · " +
          fmtTime(r.updated_at) +
          "</span>" +
          "</div>" +
          "</div>";
      }
      html += "</div>";
      $("runs-container").innerHTML = html;
    }

    // Deliveries (folded inside <details>)
    const delivs = data.deliveries || [];
    $("deliveries-summary").textContent = "Webhook deliveries (" + delivs.length + ")";
    if (delivs.length === 0) {
      $("deliveries-container").innerHTML =
        '<p class="empty-state">No webhook deliveries recorded.</p>';
    } else {
      let html = '<div class="item-list">';
      for (const d of delivs) {
        html +=
          '<div class="item">' +
          '<div class="item-primary">' +
          '<span class="item-headline">' +
          esc(d.event) +
          " · " +
          esc(d.repo) +
          (d.pr_number ? "#" + esc(d.pr_number) : "") +
          "</span>" +
          statusText(d.status) +
          "</div>" +
          '<div class="item-meta">' +
          "<span>" +
          esc(String(d.delivery_id || "").slice(0, 20)) +
          "</span>" +
          "<span>" +
          fmtTime(d.received_at) +
          "</span>" +
          "</div>" +
          "</div>";
      }
      html += "</div>";
      $("deliveries-container").innerHTML = html;
    }
  }

  async function loadOverview() {
    try {
      setGlobalError("");
      const data = await api("/api/ui/overview");
      renderOverview(data);
    } catch (err) {
      if (err.status === 401) {
        showAuthGate();
        return;
      }
      setGlobalError("Failed to load overview: " + err.message);
    }
  }

  function renderMemories() {
    const filtered = state.memories.filter((m) => {
      if (state.memFilter === "all") return true;
      return m.visibility === state.memFilter;
    });
    if (filtered.length === 0) {
      $("memories-container").innerHTML = '<p class="empty-state">No memories in this view.</p>';
      return;
    }

    let html = '<div class="item-list">';
    for (const m of filtered) {
      const visCls = m.visibility === "owner_only" ? "st--warn" : "st--accent";
      const cls = m.active ? "item" : "item is-inactive";
      html +=
        '<div class="' +
        cls +
        '">' +
        '<div class="item-prose">' +
        esc(m.rule) +
        "</div>" +
        (m.rationale ? '<div class="item-note">' + esc(m.rationale) + "</div>" : "") +
        '<div class="item-meta">' +
        "<span>" +
        esc(m.scope) +
        "/" +
        esc(m.topic) +
        ' · <span class="st ' +
        visCls +
        '">' +
        esc(m.visibility) +
        "</span></span>" +
        '<span class="item-actions">' +
        '<button class="link-btn" type="button" data-mem-edit="' +
        esc(m.id) +
        '">edit</button>' +
        '<button class="link-btn" type="button" data-mem-toggle="' +
        esc(m.id) +
        '" data-field="visibility">visibility</button>' +
        '<button class="link-btn" type="button" data-mem-toggle="' +
        esc(m.id) +
        '" data-field="active">' +
        (m.active ? "disable" : "enable") +
        "</button>" +
        "</span>" +
        "</div>" +
        "</div>";
    }
    html += "</div>";
    $("memories-container").innerHTML = html;
  }

  async function loadMemories() {
    try {
      setGlobalError("");
      const data = await api("/api/ui/memories");
      state.memories = data.memories || [];
      renderMemories();
    } catch (err) {
      if (err.status === 401) {
        showAuthGate();
        return;
      }
      setGlobalError("Failed to load memories: " + err.message);
    }
  }

  function openMemoryEditor(mem) {
    $("mem-id").value = mem ? String(mem.id) : "";
    $("mem-scope").value = mem ? mem.scope : "style";
    $("mem-topic").value = mem ? mem.topic : "";
    $("mem-visibility").value = mem ? mem.visibility : "public";
    $("mem-confidence").value = mem ? Number(mem.confidence || 0.85).toFixed(2) : "0.90";
    $("mem-rule").value = mem ? mem.rule : "";
    $("mem-rationale").value = mem ? mem.rationale || "" : "";
    $("memory-editor").hidden = false;
    $("mem-rule").focus();
  }

  async function pollJob(jobId, onProgress) {
    for (let i = 0; i < 300; i++) {
      const job = await api("/api/ui/jobs?id=" + encodeURIComponent(jobId));
      if (onProgress) onProgress(job);
      if (job.status === "done" || job.status === "failed") {
        return job;
      }
      await new Promise((r) => setTimeout(r, 900));
    }
    throw new Error("Timed out waiting for worker");
  }

  function appendChatEntry(role, body, meta) {
    const log = $("chat-log");
    const empty = log.querySelector(".empty-state");
    if (empty) empty.remove();

    const div = document.createElement("div");
    div.className = "chat-msg " + (role === "user" ? "chat-msg--user" : "chat-msg--bot");
    div.innerHTML =
      '<div class="chat-msg-head">' +
      "<span>" +
      (role === "user" ? "you" : "yanogawa") +
      "</span>" +
      "<span>" +
      esc(meta || "") +
      "</span>" +
      "</div>" +
      '<div class="chat-msg-body">' +
      esc(body) +
      "</div>";
    log.appendChild(div);
  }

  function showAuthGate() {
    state.authenticated = false;
    $("view-auth").hidden = false;
    $("app-views").hidden = true;
    $("nav-tabs").hidden = true;
    $("head-subtitle").hidden = false;
    $("btn-logout").hidden = true;
  }

  function showApp() {
    state.authenticated = true;
    $("view-auth").hidden = true;
    $("app-views").hidden = false;
    $("nav-tabs").hidden = false;
    $("head-subtitle").hidden = true;
    $("btn-logout").hidden = !state.authRequired;
    const hashTab = (window.location.hash || "#runs").replace(/^#/, "");
    selectTab(hashTab);
  }

  async function init() {
    try {
      const sess = await api("/api/ui/session");
      state.authRequired = !!sess.auth_required;
      if (sess.authenticated) {
        showApp();
      } else {
        showAuthGate();
      }
    } catch (err) {
      setGlobalError("Cannot reach Yanogawa server: " + err.message);
    }
  }

  document.querySelectorAll(".nav-btn").forEach((btn) => {
    btn.addEventListener("click", () => selectTab(btn.dataset.tab));
  });

  window.addEventListener("hashchange", () => {
    if (state.authenticated) {
      selectTab((window.location.hash || "#runs").replace(/^#/, ""));
    }
  });

  $("btn-refresh").addEventListener("click", () => loadOverview());

  $("btn-logout").addEventListener("click", async () => {
    await api("/api/ui/logout", { method: "POST" });
    showAuthGate();
  });

  $("form-login").addEventListener("submit", async (e) => {
    e.preventDefault();
    const errEl = $("auth-err");
    errEl.hidden = true;
    const btn = $("btn-login-submit");
    btn.disabled = true;
    try {
      await api("/api/ui/login", {
        method: "POST",
        body: JSON.stringify({ token: $("login-token").value }),
      });
      $("login-token").value = "";
      showApp();
    } catch (err) {
      errEl.textContent = err.message;
      errEl.hidden = false;
    } finally {
      btn.disabled = false;
    }
  });

  $("locks-container").addEventListener("click", async (e) => {
    const btn = e.target.closest("[data-release-repo]");
    if (!btn) return;
    btn.disabled = true;
    try {
      await api("/api/ui/locks/release", {
        method: "POST",
        body: JSON.stringify({
          repo: btn.dataset.releaseRepo,
          base_branch: btn.dataset.releaseBranch,
        }),
      });
      loadOverview();
    } catch (err) {
      setGlobalError("Failed to release lock: " + err.message);
      btn.disabled = false;
    }
  });

  document.querySelectorAll("[data-mem-filter]").forEach((btn) => {
    btn.addEventListener("click", () => {
      state.memFilter = btn.dataset.memFilter;
      document.querySelectorAll("[data-mem-filter]").forEach((b) => {
        b.setAttribute("aria-pressed", b === btn ? "true" : "false");
      });
      renderMemories();
    });
  });

  $("btn-new-memory").addEventListener("click", () => openMemoryEditor(null));
  $("btn-mem-cancel").addEventListener("click", () => {
    $("memory-editor").hidden = true;
  });

  $("form-memory").addEventListener("submit", async (e) => {
    e.preventDefault();
    const btn = $("btn-mem-save");
    btn.disabled = true;
    try {
      await api("/api/ui/memories/save", {
        method: "POST",
        body: JSON.stringify({
          id: $("mem-id").value ? Number($("mem-id").value) : undefined,
          scope: $("mem-scope").value,
          topic: $("mem-topic").value,
          visibility: $("mem-visibility").value,
          confidence: Number($("mem-confidence").value),
          rule: $("mem-rule").value,
          rationale: $("mem-rationale").value,
        }),
      });
      $("memory-editor").hidden = true;
      await loadMemories();
    } catch (err) {
      setGlobalError("Failed to save memory: " + err.message);
    } finally {
      btn.disabled = false;
    }
  });

  $("memories-container").addEventListener("click", async (e) => {
    const editBtn = e.target.closest("[data-mem-edit]");
    if (editBtn) {
      const m = state.memories.find((x) => String(x.id) === editBtn.dataset.memEdit);
      if (m) openMemoryEditor(m);
      return;
    }
    const togBtn = e.target.closest("[data-mem-toggle]");
    if (togBtn) {
      togBtn.disabled = true;
      try {
        await api("/api/ui/memories/toggle", {
          method: "POST",
          body: JSON.stringify({
            id: Number(togBtn.dataset.memToggle),
            field: togBtn.dataset.field,
          }),
        });
        await loadMemories();
      } catch (err) {
        setGlobalError("Failed to update memory: " + err.message);
        togBtn.disabled = false;
      }
    }
  });

  $("form-review").addEventListener("submit", async (e) => {
    e.preventDefault();
    const btn = $("btn-rev-run");
    const errEl = $("rev-err");
    const chip = $("rev-status-chip");
    const meta = $("rev-meta");
    const outWrap = $("rev-output-wrap");
    const out = $("rev-output");

    errEl.hidden = true;
    outWrap.hidden = false;
    btn.disabled = true;
    chip.className = "st st--accent";
    chip.textContent = "queued";
    meta.textContent = "waiting for worker...";
    out.textContent = "";

    try {
      const started = await api("/api/ui/review", {
        method: "POST",
        body: JSON.stringify({
          pr: $("rev-pr").value.trim(),
          installation_id: $("rev-install").value.trim() || undefined,
          model: $("rev-model").value.trim() || undefined,
          reasoning_effort: $("rev-effort").value,
          dry_run: $("rev-dry-run").checked,
        }),
      });
      const finalJob = await pollJob(started.job_id, (j) => {
        chip.textContent = j.status;
        if (j.status === "running") {
          meta.textContent = "inspecting diff and sandboxed checkout...";
        }
      });

      if (finalJob.status === "failed") {
        chip.className = "st st--bad";
        chip.textContent = "failed";
        errEl.textContent = finalJob.error || "Review failed";
        errEl.hidden = false;
        outWrap.hidden = true;
      } else {
        const r = finalJob.result || {};
        chip.className = r.verdict === "approve" ? "st st--ok" : "st st--warn";
        chip.textContent = r.verdict || "done";
        const tok = r.usage ? fmtNum(r.usage.total_tokens) : "0";
        meta.textContent =
          shortModel(r.model) +
          " · " +
          (r.turns || 0) +
          " turns · " +
          tok +
          " tok · " +
          (r.memories_used || 0) +
          " mem" +
          (r.dry_run ? " · dry-run" : "");
        out.textContent = r.rendered_comment || r.summary || "(empty)";
      }
    } catch (err) {
      chip.className = "st st--bad";
      chip.textContent = "error";
      errEl.textContent = err.message;
      errEl.hidden = false;
      outWrap.hidden = true;
    } finally {
      btn.disabled = false;
    }
  });

  $("btn-chat-clear").addEventListener("click", () => {
    state.chatHistory = [];
    $("chat-log").innerHTML =
      '<p class="empty-state">Ask Yanogawa to check a snippet or discuss a review preference.</p>';
  });

  $("form-chat").addEventListener("submit", async (e) => {
    e.preventDefault();
    const input = $("chat-input");
    const msg = input.value.trim();
    if (!msg) return;

    const btn = $("btn-chat-send");
    const errEl = $("chat-err");
    errEl.hidden = true;
    btn.disabled = true;
    input.value = "";

    const isOwner = $("chat-owner-mode").checked;
    appendChatEntry("user", msg, isOwner ? "owner" : "external");

    try {
      const started = await api("/api/ui/chat", {
        method: "POST",
        body: JSON.stringify({
          message: msg,
          history: state.chatHistory,
          is_owner: isOwner,
        }),
      });
      const finalJob = await pollJob(started.job_id);
      if (finalJob.status === "failed") {
        throw new Error(finalJob.error || "Chat failed");
      }
      const r = finalJob.result || {};
      const tok = r.usage ? fmtNum(r.usage.total_tokens) + " tok" : "";
      appendChatEntry("bot", r.reply || "", shortModel(r.model) + (tok ? " · " + tok : ""));
      state.chatHistory.push({ role: "user", content: msg });
      state.chatHistory.push({ role: "assistant", content: r.reply || "" });
      if (state.chatHistory.length > 16) {
        state.chatHistory = state.chatHistory.slice(-16);
      }
    } catch (err) {
      errEl.textContent = err.message;
      errEl.hidden = false;
    } finally {
      btn.disabled = false;
      input.focus();
    }
  });

  init();
})();
