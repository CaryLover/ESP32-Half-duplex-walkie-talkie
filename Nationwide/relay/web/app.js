"use strict";

const $ = id => document.getElementById(id);
const editor = $("editor"), form = $("editor-form");
const fields = form.elements;
const passwordDialog = $("password-dialog"), passwordForm = $("password-form");
const state = { session: null, overview: null, tab: "devices", refresh: null, edit: null };
const pending = { creating: "create", enabling: "enable", disabling: "disable", resetting: "reset", deleting: "delete" };
const operations = {
  create: "新增设备", edit: "保存设置", enable: "启用设备", disable: "停用设备",
  reset: "重置 MQTT 密码", delete: "删除设备", cancel: "取消新建登记",
};
const clock = new Intl.DateTimeFormat("zh-CN", { hour: "2-digit", minute: "2-digit", second: "2-digit", hour12: false });

function message(element, value, error = false) {
  element.textContent = value;
  element.classList.toggle("error", error);
  element.hidden = !value;
}

async function api(path, data, signal) {
  const session = state.session;
  let response;
  try {
    response = await fetch(`/api/${path}`, {
      method: data === undefined ? "GET" : "POST",
      headers: data === undefined ? {} : { "Content-Type": "application/json", "X-CSRF-Token": session?.csrf ?? "" },
      body: data === undefined ? undefined : JSON.stringify(data), signal,
    });
  } catch (error) {
    if (error.name === "AbortError") throw error;
    throw new Error("无法连接管理台，请检查访问地址和网络后重试。");
  }
  const json = await response.json().catch(() => ({}));
  if (!response.ok) {
    if (response.status === 401 && session && state.session === session) showLogin("登录已过期，请重新登录。");
    throw Object.assign(new Error(json.error ?? `请求失败（HTTP ${response.status}）。`), { status: response.status });
  }
  return json;
}

function showLogin(reason = "", error = true) {
  state.refresh?.abort();
  state.session = null;
  state.overview = null;
  if (editor.open) editor.close();
  if (passwordDialog.open) passwordDialog.close();
  $("console").hidden = true;
  $("account").hidden = true;
  $("login").hidden = false;
  message($("login-error"), reason, error);
  $("login-form").elements.user.focus();
}

function showConsole(session) {
  state.session = session;
  $("login").hidden = true;
  $("console").hidden = false;
  $("account").hidden = false;
  $("session-user").textContent = session.user;
  $("search").value = "";
  $("group-filter").value = "";
  $("last-updated").textContent = "正在加载";
  delete $("notice").dataset.refresh;
  message($("notice"), "");
  selectTab("devices");
  refresh(true);
}

async function refresh(force = false) {
  if (!state.session || (state.refresh && !force)) return;
  state.refresh?.abort();
  const request = new AbortController();
  state.refresh = request;
  $("refresh").disabled = true;
  try {
    const overview = await api("overview", undefined, request.signal);
    if (state.refresh !== request || !state.session) return;
    const changed = JSON.stringify(state.overview) !== JSON.stringify(overview);
    state.overview = overview;
    $("last-updated").textContent = `上次更新 ${clock.format(new Date())}`;
    if ($("notice").dataset.refresh === "true") {
      message($("notice"), "");
      delete $("notice").dataset.refresh;
    }
    if (changed) render();
  } catch (error) {
    if (state.session && error.name !== "AbortError" && state.refresh === request) {
      $("notice").dataset.refresh = "true";
      message($("notice"), error.message, true);
    }
  } finally {
    if (state.refresh === request) {
      state.refresh = null;
      $("refresh").disabled = false;
    }
  }
}

function option(value, text) {
  return Object.assign(document.createElement("option"), { value, textContent: text });
}

function cell(row, value, className = "") {
  const element = row.insertCell();
  element.className = className;
  if (value instanceof Node) element.append(value);
  else element.textContent = value;
  return element;
}

function badge(text, tone) {
  return Object.assign(document.createElement("span"), { textContent: text, className: `badge ${tone}` });
}

function button(text, className, click) {
  const element = Object.assign(document.createElement("button"), { type: "button", textContent: text, className: `button ${className}` });
  element.addEventListener("click", click);
  return element;
}

function render() {
  const overview = state.overview;
  $("create").disabled = !overview;
  if (!overview) {
    $("device-rows").replaceChildren();
    $("group-rows").replaceChildren();
    $("broker-health").replaceWith(Object.assign(badge("正在读取状态", "muted"), { id: "broker-health" }));
    for (const id of ["device-count", "mqtt-count", "voice-count", "group-count"]) $(id).textContent = "–";
    return;
  }
  const { devices, groups, broker_available: broker } = overview;
  $("broker-health").replaceWith(Object.assign(badge(broker ? "EMQX 管理接口可用" : "EMQX 状态不可用", broker ? "good" : "pending"), { id: "broker-health" }));
  $("device-count").textContent = devices.length;
  $("group-count").textContent = groups.length;
  $("mqtt-count").textContent = broker ? devices.filter(device => device.mqtt_online).length : "–";
  $("voice-count").textContent = devices.some(device => device.voice_ready === null)
    ? "–" : devices.filter(device => device.voice_ready).length;
  const filter = $("group-filter"), selected = filter.value;
  filter.replaceChildren(option("", "全部群组"), ...groups.map(group => option(group.id, group.name)));
  filter.value = groups.some(group => group.id === selected) ? selected : "";
  renderTables();
}

function renderTables() {
  if (!state.overview) return;
  const { devices, groups } = state.overview;
  const search = $("search").value.trim().toLowerCase();
  const filter = $("group-filter").value;
  const names = new Map(groups.map(group => [group.id, group.name]));
  const deviceRows = $("device-rows"), groupRows = $("group-rows");
  deviceRows.replaceChildren();
  groupRows.replaceChildren();
  const matches = devices.filter(device => (!filter || device.group_id === filter)
    && (!search || [device.name, device.id].some(value => value.toLowerCase().includes(search))));
  for (const device of matches) {
    const row = deviceRows.insertRow();
    cell(row, "").append(
      Object.assign(document.createElement("span"), { className: "device-name", textContent: device.name }),
      Object.assign(document.createElement("span"), { className: "device-id", textContent: device.id }),
    );
    cell(row, device.id, "mono");
    cell(row, device.id, "mono");
    cell(row, names.get(device.group_id) ?? device.group_id);
    const enabled = device.state === "enabled", disabled = device.state === "disabled";
    const lifecycle = enabled ? badge("已启用", "good") : disabled ? badge("已停用", "muted")
      : badge(device.error ? `${operations[pending[device.state]]}待处理` : "操作待确认", device.error ? "failed" : "pending");
    cell(row, lifecycle);
    cell(row, device.mqtt_online === null ? badge("未知", "pending") : device.mqtt_online ? badge("在线", "good") : badge("离线", "muted"));
    cell(row, device.voice_ready === null ? badge("未知", "pending") : device.voice_ready ? badge("可收听", "good") : badge("未就绪", "muted"));
    cell(row, button(enabled || disabled ? "管理" : "处理", "quiet", () => openDevice(device)));
  }
  if (!matches.length) cell(deviceRows.insertRow(), devices.length ? "没有匹配的设备" : "还没有登记设备", "empty").colSpan = 8;
  for (const group of groups) {
    const row = groupRows.insertRow();
    cell(row, group.name);
    cell(row, group.id, "mono");
    cell(row, devices.filter(device => device.group_id === group.id).length);
    cell(row, button("修改名称", "quiet", () => openGroup(group)));
  }
  if (!groups.length) cell(groupRows.insertRow(), "还没有群组", "empty").colSpan = 4;
}

function selectTab(tab) {
  state.tab = tab;
  for (const key of ["devices", "groups"]) {
    $(key).hidden = key !== tab;
    $(`${key}-tab`).setAttribute("aria-pressed", String(key === tab));
  }
  $("create").textContent = tab === "devices" ? "＋ 新增设备" : "＋ 新增群组";
  render();
}

function setField(name, visible, value = "", readonly = false) {
  $(`field-${name}`).hidden = !visible;
  const field = fields.namedItem(name === "group" ? "group_id" : name);
  field.disabled = !visible;
  field.value = value;
  field.readOnly = readonly;
}

function configureEditor(entity, action, item, title, detail = "") {
  state.edit = { entity, action, item };
  form.reset();
  $("editor-title").textContent = title;
  message($("editor-detail"), detail);
  message($("editor-error"), "", true);
  $("device-actions").replaceChildren();
  $("device-actions").hidden = true;
  const isDevice = entity === "device", creating = action === "create" && !item;
  const editing = action === "edit";
  $("id-label").textContent = isDevice ? "设备 ID" : "群组 ID";
  $("linked-id").hidden = !(isDevice && creating);
  setField("id", creating || editing, item?.id ?? "", !creating);
  setField("name", creating || editing, item?.name ?? "");
  const groups = state.overview?.groups ?? [];
  fields.group_id.replaceChildren(...groups.map(group => option(group.id, `${group.name} · ${group.id}`)));
  setField("group", isDevice && (creating || editing), item?.group_id ?? groups[0]?.id ?? "");
  setField("password", isDevice && ["create", "enable", "reset"].includes(action));
  setField("confirm", isDevice && ["delete", "cancel"].includes(action));
  $("save-editor").textContent = isDevice ? (item?.state in pending && action !== "cancel" ? "重试" : operations[action])
    : creating ? "新增群组" : "保存名称";
  $("save-editor").className = `button ${action === "delete" || action === "cancel" ? "danger-fill" : "primary"}`;
  if (!editor.open) editor.showModal();
  (form.querySelector("label:not([hidden]) input:not([readonly])") || $("save-editor")).focus();
}

function openGroup(group = null) {
  configureEditor("group", group ? "edit" : "create", group, group ? "修改群组名称" : "新增群组");
}

function actionButtons(device, actions) {
  const area = $("device-actions");
  area.hidden = false;
  for (const action of actions) {
    const destructive = ["delete", "cancel"].includes(action);
    area.append(button(operations[action], destructive ? "secondary danger" : "secondary", () => openAction(device, action)));
  }
}

function openDevice(device) {
  const action = pending[device.state];
  if (action) {
    openAction(device, action);
    if (action === "create") actionButtons(device, ["cancel"]);
    return;
  }
  configureEditor("device", "edit", device, "管理设备", "调整群组后，设备会重新登记并离开原群组的通话。");
  actionButtons(device, device.state === "enabled" ? ["reset", "disable", "delete"] : ["enable", "delete"]);
}

function openAction(device, action) {
  const details = {
    create: "重新输入 MQTT 密码以继续登记。",
    enable: "设定 MQTT 密码后，设备可用此密码重新连接。",
    disable: "停用将移除 MQTT 账号并断开连接。再次启用时需填写 MQTT 密码。",
    reset: "保存新密码后将断开现有 MQTT 连接，设备需使用新密码重连。",
    delete: "登记记录和 MQTT 账号将被删除。请输入设备 ID 确认。",
    cancel: "取消待完成的登记前，后台会检查同名 MQTT 账号是否存在。",
  };
  configureEditor("device", action, device, operations[action], `${device.name}（${device.id}）。${details[action]}`);
  if (device.error && action !== "cancel") message($("editor-error"), device.error, true);
}

$("login-form").addEventListener("submit", async event => {
  event.preventDefault();
  const login = event.currentTarget, submit = login.querySelector("button");
  submit.disabled = true;
  message($("login-error"), "", true);
  try {
    const session = await api("login", Object.fromEntries(new FormData(login)));
    login.reset();
    showConsole(session);
  } catch (error) {
    login.elements.password.value = "";
    message($("login-error"), error.message, true);
  } finally {
    submit.disabled = false;
  }
});

$("logout").addEventListener("click", async () => {
  try {
    await api("logout", {});
    showLogin();
  } catch (error) {
    if (state.session) message($("notice"), error.message, true);
  }
});

$("change-password").addEventListener("click", () => {
  passwordForm.reset();
  message($("password-error"), "", true);
  passwordDialog.showModal();
});

const cancelPassword = $("cancel-password"), savePassword = $("save-password");
cancelPassword.addEventListener("click", () => passwordDialog.close());
passwordDialog.addEventListener("cancel", event => {
  if (savePassword.disabled) event.preventDefault();
});
passwordDialog.addEventListener("close", () => passwordForm.reset());
passwordForm.addEventListener("submit", async event => {
  event.preventDefault();
  const data = Object.fromEntries(new FormData(passwordForm));
  if (data.new_password !== data.confirm_password) {
    message($("password-error"), "两次输入的新密码不一致。", true);
    passwordForm.elements.confirm_password.focus();
    return;
  }
  savePassword.disabled = cancelPassword.disabled = true;
  message($("password-error"), "", true);
  try {
    await api("password", data);
    showLogin("密码已修改，请使用新密码重新登录。", false);
  } catch (error) {
    if (passwordDialog.open) message($("password-error"), error.message, true);
  } finally {
    savePassword.disabled = cancelPassword.disabled = false;
  }
});

$("devices-tab").addEventListener("click", () => selectTab("devices"));
$("groups-tab").addEventListener("click", () => selectTab("groups"));
$("refresh").addEventListener("click", () => refresh(true));
$("search").addEventListener("input", renderTables);
$("group-filter").addEventListener("change", renderTables);
$("create").addEventListener("click", () => {
  if (state.tab === "groups") openGroup();
  else if (!state.overview.groups.length) {
    selectTab("groups");
    openGroup();
  } else configureEditor("device", "create", null, "新增设备");
});

for (const id of ["cancel-editor", "close-editor"]) $(id).addEventListener("click", () => editor.close());
editor.addEventListener("cancel", event => { if ($("save-editor").disabled) event.preventDefault(); });
editor.addEventListener("close", () => { fields.password.value = ""; state.edit = null; });
form.addEventListener("submit", async event => {
  event.preventDefault();
  const { entity, action, item } = state.edit;
  const data = Object.fromEntries(new FormData(form));
  if (item) data.id = item.id;
  const controls = [...form.querySelectorAll("button")];
  controls.forEach(control => { control.disabled = true; });
  message($("editor-error"), "", true);
  try {
    await api(`${entity}/${action}`, data);
    editor.close();
    delete $("notice").dataset.refresh;
    message($("notice"), "操作已完成。");
  } catch (error) {
    fields.password.value = "";
    if (editor.open) message($("editor-error"), error.message, true);
  } finally {
    controls.forEach(control => { control.disabled = false; });
    refresh(true);
  }
});

api("session").then(showConsole).catch(error => showLogin(error.status === 401 ? "" : error.message));
setInterval(() => { if (!document.hidden) refresh(); }, 5000);
