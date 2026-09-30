"use strict";

// A standalone frontend deployment sets window.SERAPH_CONFIG.apiBaseUrl (see
// config.js) to the backend's origin; the bundled deployment ships an empty
// default so requests stay same-origin and behavior is unchanged.
const API_BASE_URL = (window.SERAPH_CONFIG && window.SERAPH_CONFIG.apiBaseUrl) || "";

function apiUrl(path) {
  if (!API_BASE_URL) return path;
  return `${API_BASE_URL.replace(/\/+$/, "")}${path}`;
}

const loginView = document.querySelector("#login-view");
const appView = document.querySelector("#app-view");
const loginForm = document.querySelector("#login-form");
const loginError = document.querySelector("#login-error");
const chatForm = document.querySelector("#chat-form");
const messageInput = document.querySelector("#message");
const messages = document.querySelector("#messages");
const documentsList = document.querySelector("#documents-list");
const toast = document.querySelector("#toast");

let accessToken = "";
let currentUserRole = "";
let llmProviderConfigured = false;
let sessionId = newSessionId();
let documentCursor = "";
let activityCursor = null;
let toastTimer = 0;

const settingDefinitions = {
  mcp: {
    title: "MCP server",
    fields: [
      { name: "name", label: "Name", required: true, maxLength: 128 },
      { name: "endpoint", label: "Endpoint URL", type: "url", required: true, maxLength: 2048 },
      { name: "enabled", label: "Enabled", type: "checkbox", defaultValue: true }
    ]
  },
  webhooks: {
    title: "Webhook",
    fields: [
      { name: "name", label: "Name", required: true, maxLength: 128 },
      { name: "endpoint", label: "HTTPS endpoint URL", type: "url", required: true, maxLength: 2048 },
      { name: "events", label: "Events (comma-separated)", required: true, maxLength: 512 },
      { name: "enabled", label: "Enabled", type: "checkbox", defaultValue: true }
    ]
  },
  skills: {
    title: "Skill",
    fields: [
      { name: "name", label: "Name", required: true, maxLength: 128 },
      { name: "description", label: "Description", maxLength: 512 },
      { name: "instructions", label: "Instructions", type: "textarea", required: true, maxLength: 16000 },
      { name: "enabled", label: "Enabled", type: "checkbox", defaultValue: true }
    ]
  },
  automations: {
    title: "Automation",
    fields: [
      { name: "name", label: "Name", required: true, maxLength: 128 },
      { name: "prompt", label: "Prompt", type: "textarea", required: true, maxLength: 16000 },
      { name: "schedule", label: "Cron schedule (5 fields)", required: true, maxLength: 128 },
      { name: "enabled", label: "Enabled", type: "checkbox", defaultValue: false }
    ]
  },
  tools: {
    title: "Tool access",
    fields: [
      { name: "name", label: "Tool", type: "tool", required: true },
      { name: "enabled", label: "Enabled", type: "checkbox", defaultValue: true }
    ]
  }
};

function applyTheme(theme) {
  const normalized = ["light", "dark", "system"].includes(theme) ? theme : "system";
  document.documentElement.dataset.theme = normalized;
  for (const button of document.querySelectorAll("[data-theme-choice]")) {
    button.setAttribute("aria-pressed", String(button.dataset.themeChoice === normalized));
  }
  return normalized;
}

function loadTheme() {
  applyTheme("system");
}

async function loadAccountTheme() {
  try {
    const result = await api("/v1/settings/theme");
    applyTheme(result.theme);
  } catch (error) {
    notify(`Could not load your account theme: ${error.message}`, true);
  }
}

function newSessionId() {
  return crypto.randomUUID().replaceAll("-", "");
}

function notify(message, isError = false) {
  toast.textContent = message;
  toast.classList.toggle("toast-error", isError);
  toast.classList.add("visible");
  window.clearTimeout(toastTimer);
  toastTimer = window.setTimeout(() => toast.classList.remove("visible"), 3400);
}

async function api(path, options = {}) {
  const headers = new Headers(options.headers || {});
  if (accessToken) headers.set("Authorization", `Bearer ${accessToken}`);
  if (options.body !== undefined) headers.set("Content-Type", "application/json");
  const response = await fetch(apiUrl(path), { ...options, headers });
  const text = await response.text();
  let body = {};
  if (text) {
    try {
      body = JSON.parse(text);
    } catch {
      throw new Error("The server returned an unreadable response.");
    }
  }
  if (!response.ok) {
    if (response.status === 401 && accessToken) {
      clearSession();
      showLogin();
    }
    throw new Error(body.error || `Request failed (${response.status}).`);
  }
  return body;
}

function clearSession() {
  accessToken = "";
  currentUserRole = "";
  llmProviderConfigured = false;
}

function showLogin() {
  clearSession();
  appView.hidden = true;
  loginView.hidden = false;
  loginForm.reset();
  loginError.textContent = "";
}

function showApp(user) {
  loginView.hidden = true;
  appView.hidden = false;
  currentUserRole = user.role || "";
  document.querySelector("#account-form").reset();
  document.querySelector("#account-result").textContent = "";
  document.querySelector("#account-error").textContent = "";
  document.querySelector("#account-error").hidden = true;
  document.querySelector('[data-view="activity"]').hidden = currentUserRole !== "admin";
  document.querySelector('[data-setting="monitor"]').hidden = currentUserRole !== "admin";
  document.querySelector('[data-setting="providers"]').hidden =
    currentUserRole !== "admin";
  document.querySelector('[data-view="accounts"]').hidden =
    currentUserRole !== "admin" && currentUserRole !== "power_user";
  document.querySelector('[data-view="settings"]').hidden =
    currentUserRole === "power_user";
  const canAssignPowerUsers = currentUserRole === "admin";
  document.querySelector("#new-account-role-label").hidden = !canAssignPowerUsers;
  document.querySelector("#new-account-role").hidden = !canAssignPowerUsers;
  document.querySelector("#account-role-note").textContent = canAssignPowerUsers
    ? "Administrators can provision regular or Power User accounts."
    : "Power Users can provision regular User accounts only.";
  document.querySelector("#account-provisioning-description").textContent =
    canAssignPowerUsers
      ? "Administrators can add User and Power User accounts."
      : "You can add regular User accounts; only an administrator can grant Power User access.";
  const displayName = user.display_name || user.email;
  document.querySelector("#profile-name").textContent = displayName;
  document.querySelector("#profile-email").textContent = user.email;
  const initial = (displayName.trim()[0] || "H").toUpperCase();
  document.querySelector("#avatar").textContent = initial;
  document.querySelector("#top-avatar").textContent = initial;
  setLlmProviderStatus({ configured: false }, "Checking provider setup…");
}

function setLlmProviderStatus(status, fallbackMessage = "") {
  llmProviderConfigured = status.configured === true;
  const notice = document.querySelector("#provider-setup-required");
  const configureLink = document.querySelector("#provider-setup-link");
  const message = document.querySelector("#provider-setup-message");
  const chatDisabled = !llmProviderConfigured;
  message.textContent = fallbackMessage || (currentUserRole === "admin"
    ? "Configure an LLM provider in Settings before starting a chat."
    : "An administrator must configure an LLM provider before Seraph Agent can chat.");
  notice.hidden = !chatDisabled;
  configureLink.hidden = !chatDisabled || currentUserRole !== "admin";
  messageInput.disabled = chatDisabled;
  document.querySelector("#send-message").disabled = chatDisabled;

  const provider = status.provider || {};
  const name = document.querySelector("#llm-provider-name");
  const baseUrl = document.querySelector("#llm-provider-base-url");
  const model = document.querySelector("#llm-provider-model");
  name.value = provider.name || "";
  baseUrl.value = provider.base_url || "";
  model.value = provider.model || "";
  document.querySelector("#llm-provider-api-key").value = "";
  document.querySelector("#llm-provider-clear-key").checked = false;
  document.querySelector("#llm-provider-key-status").textContent =
    provider.credential_configured
      ? "A provider key is saved; leave the field blank to keep it."
      : "No provider key is saved.";
  const connectionStatus =
    document.querySelector("#llm-provider-connection-status");
  connectionStatus.textContent = llmProviderConfigured
    ? `Active · ${provider.name || provider.model || "provider"}`
    : "Setup required";
  connectionStatus.classList.toggle("ready-status", llmProviderConfigured);
  const encryptionNote = document.querySelector("#llm-provider-setup-note");
  encryptionNote.textContent = status.credential_encryption_ready
    ? "Chat remains disabled until an administrator saves a provider. API credentials are encrypted at rest with the dedicated server encryption key; existing environment API keys are not used."
    : "Chat remains disabled until an administrator saves a provider. To save a provider API key, the operator must first set a dedicated HERMES_PROVIDER_ENCRYPTION_KEY on the server. A local no-key provider can be configured without it. Existing environment API keys are not used.";
  document.querySelector("#remove-llm-provider").hidden =
    !llmProviderConfigured || currentUserRole !== "admin";
}

async function refreshLlmProviderStatus() {
  try {
    const status = await api("/v1/llm/status");
    setLlmProviderStatus(status);
  } catch (error) {
    setLlmProviderStatus(
      { configured: false },
      `Provider setup status could not be verified: ${error.message}`,
    );
  }
}

function element(tag, className, text) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined) node.textContent = text;
  return node;
}

function addMessage(role, content, pending = false) {
  const row = element("div", `message-row ${role === "user" ? "user-message" : "assistant-message"}`);
  const avatar = element("div", "message-avatar", role === "user" ? "Y" : "H");
  avatar.setAttribute("aria-hidden", "true");
  const bubble = element("div", `message-bubble${pending ? " pending" : ""}`, content);
  row.append(avatar, bubble);
  messages.append(row);
  messages.scrollTop = messages.scrollHeight;
  return bubble;
}

function renderApproval(approval, bubble) {
  bubble.textContent = "This action is waiting for your approval. Nothing has been changed yet.";
  bubble.classList.remove("pending");
  const card = element("article", "approval-card");
  const title = element("h3", "approval-title", "Seraph Agent is asking for permission");
  const description = element("p", "approval-description",
    "Review the exact action below. It will run only if you approve it.");
  const args = element("pre", "approval-arguments", JSON.stringify(approval.arguments, null, 2));
  const actions = element("div", "approval-actions");
  const reject = element("button", "reject-button", "Reject");
  const approve = element("button", "approve-button", "Approve action");
  reject.type = "button";
  approve.type = "button";
  reject.addEventListener("click", () => decideApproval(approval.approval_id, "reject", actions));
  approve.addEventListener("click", () => decideApproval(approval.approval_id, "approve", actions));
  actions.append(reject, approve);
  card.append(title, description, args, actions);
  messages.append(card);
  messages.scrollTop = messages.scrollHeight;
}

async function decideApproval(id, decision, actions) {
  for (const button of actions.querySelectorAll("button")) button.disabled = true;
  try {
    const result = await api(`/v1/approvals/${encodeURIComponent(id)}/decision`, {
      method: "POST",
      body: JSON.stringify({ decision })
    });
    actions.replaceChildren(element("span", "muted",
      result.status === "executed" ? "Approved and executed." : "Request rejected."));
    if (result.status === "executed") notify("The approved action was completed.");
  } catch (error) {
    for (const button of actions.querySelectorAll("button")) button.disabled = false;
    notify(error.message, true);
  }
}

async function sendMessage(text) {
  if (!llmProviderConfigured) {
    setLlmProviderStatus(
      { configured: false },
      "An administrator must configure an LLM provider before Seraph Agent can chat.",
    );
    return;
  }
  addMessage("user", text);
  const pending = addMessage("assistant", "Thinking…", true);
  const submit = document.querySelector("#send-message");
  submit.disabled = true;
  try {
    const result = await api("/v1/chat", {
      method: "POST",
      body: JSON.stringify({ session_id: sessionId, message: text })
    });
    pending.textContent = result.message;
    pending.classList.remove("pending");
    for (const approval of result.approval_requests || []) renderApproval(approval, pending);
  } catch (error) {
    pending.textContent = error.message;
    pending.classList.remove("pending");
    pending.classList.add("error-message");
  } finally {
    submit.disabled = false;
    messageInput.focus();
  }
}

function appendDocument(document) {
  const card = element("article", "document-card");
  const icon = element("div", "document-icon", "▤");
  icon.setAttribute("aria-hidden", "true");
  const copy = element("div", "document-copy");
  copy.append(element("strong", "", document.title || "Untitled document"));
  copy.append(element("p", "", "Available in chat · visible only to you."));
  const remove = element("button", "delete-document", "×");
  remove.type = "button";
  remove.title = "Delete document";
  remove.setAttribute("aria-label", `Delete ${document.title || "document"}`);
  remove.addEventListener("click", () => deleteDocument(document.document_id));
  card.append(icon, copy, remove);
  documentsList.append(card);
}

async function loadDocuments(append = false) {
  if (!append) {
    documentCursor = "";
    documentsList.replaceChildren(element("p", "empty-library", "Loading your documents…"));
  } else {
    documentsList.querySelector(".load-more-documents")?.remove();
  }
  try {
    const query = new URLSearchParams({ limit: "20" });
    if (documentCursor) query.set("cursor", documentCursor);
    const result = await api(`/v1/rag/private/documents?${query}`);
    if (!append) documentsList.replaceChildren();
    const documents = result.documents || [];
    if (!documents.length && !append) {
      documentsList.append(element("p", "empty-library",
        "Your library is empty. Add a document above and Seraph Agent can use it in your chats."));
      return;
    }
    for (const document of documents) appendDocument(document);
    documentCursor = result.next_cursor || "";
    if (documentCursor) {
      const loadMore = element("button", "text-button load-more-documents", "Load more");
      loadMore.type = "button";
      loadMore.addEventListener("click", () => loadDocuments(true));
      documentsList.append(loadMore);
    }
  } catch (error) {
    if (!append) documentsList.replaceChildren();
    documentsList.append(element("p", "empty-library", error.message));
  }
}

async function deleteDocument(id) {
  if (!window.confirm("Delete this private document? This cannot be undone.")) return;
  try {
    await api(`/v1/rag/private/documents/${encodeURIComponent(id)}`, { method: "DELETE" });
    await loadDocuments();
    notify("Document deleted.");
  } catch (error) {
    notify(error.message, true);
  }
}

loginForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  loginError.textContent = "";
  const submit = loginForm.querySelector("button[type=submit]");
  submit.disabled = true;
  try {
    const data = new FormData(loginForm);
    const result = await api("/v1/auth/login", {
      method: "POST",
      body: JSON.stringify({ email: data.get("email"), password: data.get("password") })
    });
    accessToken = result.access_token;
    sessionId = newSessionId();
    showApp(result.user);
    await loadAccountTheme();
    await refreshLlmProviderStatus();
  } catch (error) {
    loginError.textContent = error.message;
  } finally {
    submit.disabled = false;
  }
});

chatForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  const text = messageInput.value.trim();
  if (!text) return;
  messageInput.value = "";
  messageInput.style.height = "";
  await sendMessage(text);
});

messageInput.addEventListener("input", () => {
  messageInput.style.height = "auto";
  messageInput.style.height = `${Math.min(messageInput.scrollHeight, 150)}px`;
});

document.querySelector("#new-chat").addEventListener("click", () => {
  sessionId = newSessionId();
  messages.replaceChildren();
  const welcome = element("div", "welcome-card");
  welcome.append(element("div", "welcome-icon", "✳"));
  const text = element("div");
  text.append(element("strong", "", "A fresh conversation."));
  text.append(element("p", "", "What would you like to work on?"));
  welcome.append(text);
  messages.append(welcome);
  selectView("chat");
  messageInput.focus();
});

function selectView(name) {
  const allowed = {
    activity: currentUserRole === "admin",
    accounts: currentUserRole === "admin" || currentUserRole === "power_user",
    settings: currentUserRole !== "power_user"
  };
  const view = Object.hasOwn(allowed, name) && !allowed[name] ? "chat" : name;
  const isChat = view === "chat";
  const isDocuments = view === "documents";
  const isActivity = view === "activity";
  const isAccounts = view === "accounts";
  document.querySelector("#chat-view").hidden = !isChat;
  document.querySelector("#documents-view").hidden = !isDocuments;
  document.querySelector("#activity-view").hidden = !isActivity;
  document.querySelector("#accounts-view").hidden = !isAccounts;
  document.querySelector("#settings-view").hidden = view !== "settings";
  document.querySelector("#section-name").textContent =
    isChat ? "Chat" : isDocuments ? "My documents" :
      isActivity ? "Activity log" : isAccounts ? "Add accounts" : "Settings";
  for (const button of document.querySelectorAll(".nav-item")) {
    button.classList.toggle("active", button.dataset.view === view);
  }
  if (isDocuments) loadDocuments();
  if (isActivity) loadActivity();
  if (name === "settings") {
    const active = document.querySelector(".settings-nav-item.active");
    selectSettingsSection(active?.dataset.setting || "theme");
  }
}

for (const button of document.querySelectorAll(".nav-item")) {
  button.addEventListener("click", () => selectView(button.dataset.view));
}

document.querySelector("#account-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  const form = event.currentTarget;
  const submit = document.querySelector("#create-account");
  const result = document.querySelector("#account-result");
  const error = document.querySelector("#account-error");
  const payload = {
    email: form.elements.namedItem("email").value.trim()
  };
  const displayName = form.elements.namedItem("display_name").value.trim();
  if (displayName) payload.display_name = displayName;
  const password = form.elements.namedItem("password").value;
  if (password) payload.password = password;
  if (currentUserRole === "admin") {
    payload.role = form.elements.namedItem("role").value;
  }
  submit.disabled = true;
  result.textContent = "";
  error.textContent = "";
  error.hidden = true;
  try {
    const created = await api("/v1/admin/users", {
      method: "POST",
      body: JSON.stringify(payload)
    });
    form.reset();
    result.textContent =
      `Created ${created.user.display_name || created.user.email} as ${created.user.role.replace("_", " ")}.`;
    notify("User account created.");
  } catch (requestError) {
    error.textContent = requestError.message;
    error.hidden = false;
  } finally {
    submit.disabled = false;
  }
});

document.querySelector("#refresh-activity").addEventListener("click", () => loadActivity());
document.querySelector("#load-more-activity").addEventListener("click", () => loadActivity(true));

function selectSettingsSection(name) {
  if (name === "monitor" && currentUserRole !== "admin") return;
  if (name === "providers" && currentUserRole !== "admin") return;
  for (const button of document.querySelectorAll(".settings-nav-item")) {
    button.classList.toggle("active", button.dataset.setting === name);
  }
  for (const panel of document.querySelectorAll("[data-setting-panel]")) {
    panel.hidden = panel.dataset.settingPanel !== name;
  }
  if (name === "monitor" && accessToken) {
    loadMonitorConfiguration();
  } else if (name === "providers" && accessToken) {
    refreshLlmProviderStatus();
  } else if (name !== "theme" && accessToken) {
    loadSettingsCategory(name);
  }
}

function renderMonitorState(result) {
  const configuration = result.configuration || {};
  const delivery = result.delivery || {};
  document.querySelector("#monitor-endpoint").value = configuration.endpoint || "";
  document.querySelector("#monitor-bearer-token").value = "";
  document.querySelector("#monitor-enabled").checked = Boolean(configuration.enabled);
  const status = document.querySelector("#monitor-connection-status");
  status.textContent = delivery.connected ? "Connected" :
    configuration.enabled ? "Waiting for first report" : "Reporting disabled";
  status.classList.toggle("ready-status", Boolean(delivery.connected));
  const details = document.querySelector("#monitor-delivery-details");
  const lastHeartbeat = Number(delivery.last_heartbeat_at || 0);
  const reportedAt = lastHeartbeat > 0
    ? new Date(lastHeartbeat * 1000).toLocaleString()
    : "No successful heartbeat yet";
  details.textContent = `Instance ${configuration.instance_id || "not assigned"} · ` +
    `${configuration.credential_configured ? "Credential saved" : "Credential missing"} · ` +
    `${reportedAt}`;
  const error = document.querySelector("#monitor-error");
  error.textContent = delivery.last_error || "";
  error.hidden = !delivery.last_error;
}

async function loadMonitorConfiguration() {
  try {
    renderMonitorState(await api("/v1/admin/monitor"));
  } catch (error) {
    document.querySelector("#monitor-error").textContent = error.message;
    document.querySelector("#monitor-error").hidden = false;
  }
}

const monitorForm = document.querySelector("#monitor-form");
document.querySelector("#refresh-monitor").addEventListener("click", () => {
  loadMonitorConfiguration();
});
monitorForm.addEventListener("submit", async (event) => {
  event.preventDefault();
  const save = monitorForm.querySelector('[type="submit"]');
  const payload = {
    endpoint: monitorForm.elements.namedItem("endpoint").value.trim(),
    enabled: monitorForm.elements.namedItem("enabled").checked
  };
  const token = monitorForm.elements.namedItem("bearer_token").value;
  if (token) payload.bearer_token = token;
  save.disabled = true;
  try {
    const result = await api("/v1/admin/monitor", {
      method: "PUT",
      body: JSON.stringify(payload)
    });
    renderMonitorState(result);
    notify("Master Monitor settings saved.");
  } catch (error) {
    notify(error.message, true);
  } finally {
    save.disabled = false;
  }
});

document.querySelector("#test-monitor").addEventListener("click", async (event) => {
  const button = event.currentTarget;
  button.disabled = true;
  try {
    renderMonitorState(await api("/v1/admin/monitor/test", { method: "POST" }));
    notify("Monitor heartbeat and pending event report sent.");
  } catch (error) {
    document.querySelector("#monitor-error").textContent = error.message;
    document.querySelector("#monitor-error").hidden = false;
    notify(error.message, true);
  } finally {
    button.disabled = false;
  }
});

function renderSettingField(category, field, value) {
  const label = element("label", "settings-field", field.label);
  const id = `setting-${category}-${field.name}`;
  let input;
  if (field.type === "textarea") {
    input = element("textarea");
    input.rows = 4;
  } else if (field.type === "tool") {
    input = element("select");
    const placeholder = element("option", "", "Choose a tool");
    placeholder.value = "";
    input.append(placeholder);
  } else {
    input = element("input");
    input.type = field.type || "text";
  }
  input.id = id;
  input.name = field.name;
  input.required = Boolean(field.required);
  if (field.maxLength) input.maxLength = field.maxLength;
  if (field.type === "checkbox") {
    input.checked = value === undefined ? Boolean(field.defaultValue) : Boolean(value);
    label.classList.add("settings-checkbox-field");
    label.replaceChildren(input, element("span", "", field.label));
  } else {
    label.htmlFor = id;
    if (field.type === "tool") {
      input.dataset.toolOptions = "true";
      if (value) input.dataset.selectedTool = value;
    } else if (field.name === "events") {
      input.value = Array.isArray(value) ? value.join(", ") : value || "";
      input.placeholder = "chat.completed";
    } else {
      input.value = value === undefined ? "" : String(value);
    }
    label.append(input);
  }
  return label;
}

async function showSettingForm(category, record = null) {
  const definition = settingDefinitions[category];
  const form = document.querySelector(`[data-settings-form="${category}"]`);
  if (!definition || !form) return;
  form.replaceChildren();
  form.dataset.settingId = record?.id || "";
  form.append(element("h3", "", record ? `Edit ${definition.title}` : `Add ${definition.title}`));

  for (const field of definition.fields) {
    const control = renderSettingField(category, field, record?.config?.[field.name]);
    form.append(control);
  }
  const actions = element("div", "settings-form-actions");
  const save = element("button", "primary-button compact-button", "Save configuration");
  save.type = "submit";
  const cancel = element("button", "text-button", "Cancel");
  cancel.type = "button";
  cancel.addEventListener("click", () => {
    form.hidden = true;
    form.reset();
  });
  actions.append(save, cancel);
  form.append(actions);
  form.hidden = false;
  if (category === "tools") {
    try {
      const result = await api("/v1/tools");
      const select = form.querySelector("[data-tool-options]");
      const selected = select.dataset.selectedTool || "";
      for (const tool of result.tools || []) {
        const option = element("option", "", tool.name);
        option.value = tool.name;
        option.selected = tool.name === selected;
        select.append(option);
      }
    } catch (error) {
      form.hidden = true;
      notify(`Could not load available tools: ${error.message}`, true);
    }
  }
}

function summarizeSetting(category, config) {
  const keys = {
    mcp: ["endpoint"],
    webhooks: ["endpoint", "events"],
    skills: ["description"],
    automations: ["schedule"],
    tools: [],
    providers: ["base_url", "model"]
  }[category] || [];
  return keys.filter((key) => config[key] !== undefined)
    .map((key) => Array.isArray(config[key]) ? config[key].join(", ") : config[key])
    .join(" · ");
}

function renderSettingRecord(category, record) {
  const card = element("article", "setting-record");
  const details = element("div", "setting-record-details");
  const title = element("strong", "", record.config.name || "Unnamed configuration");
  const summary = summarizeSetting(category, record.config);
  details.append(title);
  if (summary) details.append(element("p", "muted", summary));
  if (record.config.enabled === false) {
    details.append(element("span", "setting-disabled", "Disabled"));
  } else {
    details.append(element("span", "setting-enabled", "Enabled"));
  }
  const actions = element("div", "setting-record-actions");
  const edit = element("button", "text-button", "Edit");
  edit.type = "button";
  edit.addEventListener("click", () => showSettingForm(category, record));
  actions.append(edit);
  if (record.id) {
    const remove = element("button", "text-button setting-delete", "Delete");
    remove.type = "button";
    remove.addEventListener("click", () => deleteSetting(category, record.id));
    actions.append(remove);
  }
  card.append(details, actions);
  return card;
}

async function loadSettingsCategory(category) {
  const container = document.querySelector(`[data-settings-items="${category}"]`);
  if (!container || !settingDefinitions[category]) return;
  container.replaceChildren(element("p", "muted", "Loading saved configuration…"));
  try {
    const result = await api(`/v1/settings/${category}`);
    let records = result.settings || [];
    if (category === "tools") {
      const catalog = await api("/v1/tools");
      const configured = new Map(records.map((record) => [record.config.name, record]));
      records = (catalog.tools || []).map((tool) =>
        configured.get(tool.name) || {
          id: null,
          config: { name: tool.name, enabled: tool.enabled }
        });
    }
    container.replaceChildren();
    if (!records.length) {
      container.append(element("p", "muted", "No saved configuration yet."));
      return;
    }
    for (const record of records) container.append(renderSettingRecord(category, record));
  } catch (error) {
    container.replaceChildren(element("p", "error-message", error.message));
  }
}

async function deleteSetting(category, id) {
  if (!window.confirm("Delete this saved configuration?")) return;
  try {
    await api(`/v1/settings/${category}/${encodeURIComponent(id)}`, { method: "DELETE" });
    notify("Configuration deleted.");
    await loadSettingsCategory(category);
  } catch (error) {
    notify(error.message, true);
  }
}

function readSettingForm(category, form) {
  const config = {};
  for (const field of settingDefinitions[category].fields) {
    const input = form.elements.namedItem(field.name);
    if (field.type === "checkbox") {
      config[field.name] = input.checked;
    } else if (field.name === "events") {
      config[field.name] = input.value.split(",").map((event) => event.trim()).filter(Boolean);
    } else {
      config[field.name] = input.value.trim();
    }
  }
  return config;
}

function renderActivityEvent(event) {
  const card = element("article", "activity-event");
  const heading = element("div", "activity-event-heading");
  const route = element("strong", "activity-route", `${event.method} ${event.path}`);
  const status = element("span", `activity-status${event.status >= 400 ? " activity-failure" : ""}`,
    String(event.status));
  heading.append(route, status);
  const details = element("p", "activity-details");
  const actor = event.actor_email || "Anonymous / unverified";
  const occurredAt = new Date(Number(event.occurred_at) * 1000).toLocaleString();
  details.textContent =
    `Request #${event.id} · ${occurredAt} · ${actor} · ${event.client_ip || "unknown address"} · ${event.duration_ms} ms`;
  card.append(heading, details);
  return card;
}

async function loadActivity(append = false) {
  const list = document.querySelector("#activity-list");
  const more = document.querySelector("#load-more-activity");
  if (!list || currentUserRole !== "admin") return;
  if (!append) {
    activityCursor = null;
    list.replaceChildren(element("p", "muted", "Loading activity…"));
  }
  more.disabled = true;
  try {
    const query = new URLSearchParams({ limit: "50" });
    if (append && activityCursor) query.set("cursor", String(activityCursor));
    const result = await api(`/v1/admin/activity?${query}`);
    if (!append) list.replaceChildren();
    const events = result.events || [];
    if (!events.length && !append) {
      list.append(element("p", "empty-library", "No activity has been recorded yet."));
    }
    for (const event of events) list.append(renderActivityEvent(event));
    activityCursor = result.next_cursor || null;
    more.hidden = !activityCursor;
  } catch (error) {
    if (!append) list.replaceChildren();
    list.append(element("p", "error-message", error.message));
  } finally {
    more.disabled = false;
  }
}

for (const button of document.querySelectorAll(".settings-nav-item")) {
  button.addEventListener("click", () => selectSettingsSection(button.dataset.setting));
}

for (const button of document.querySelectorAll("[data-settings-add]")) {
  button.addEventListener("click", () => showSettingForm(button.dataset.settingsAdd));
}

for (const form of document.querySelectorAll("[data-settings-form]")) {
  form.addEventListener("submit", async (event) => {
    event.preventDefault();
    const category = form.dataset.settingsForm;
    const id = form.dataset.settingId;
    const config = readSettingForm(category, form);
    const save = form.querySelector('[type="submit"]');
    save.disabled = true;
    try {
      const path = `/v1/settings/${category}${id ? `/${encodeURIComponent(id)}` : ""}`;
      await api(path, {
        method: id ? "PUT" : "POST",
        body: JSON.stringify(config)
      });
      form.hidden = true;
      form.reset();
      notify("Configuration saved to your account.");
      await loadSettingsCategory(category);
    } catch (error) {
      notify(error.message, true);
    } finally {
      save.disabled = false;
    }
  });
}

for (const button of document.querySelectorAll("[data-theme-choice]")) {
  button.addEventListener("click", async () => {
    const previous = document.documentElement.dataset.theme;
    const theme = button.dataset.themeChoice;
    button.disabled = true;
    try {
      const saved = await api("/v1/settings/theme", {
        method: "PUT",
        body: JSON.stringify({ theme })
      });
      applyTheme(saved.theme);
      notify("Color theme saved to your account.");
    } catch (error) {
      applyTheme(previous);
      notify(`Theme could not be saved: ${error.message}`, true);
    } finally {
      button.disabled = false;
    }
  });
}

document.querySelector("#provider-setup-link").addEventListener("click", () => {
  selectView("settings");
  selectSettingsSection("providers");
});

document.querySelector("#llm-provider-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  const form = event.currentTarget;
  const save = document.querySelector("#save-llm-provider");
  const error = document.querySelector("#llm-provider-error");
  const data = new FormData(form);
  error.hidden = true;
  save.disabled = true;
  try {
    const status = await api("/v1/admin/llm-provider", {
      method: "PUT",
      body: JSON.stringify({
        name: String(data.get("name")).trim(),
        base_url: String(data.get("base_url")).trim(),
        model: String(data.get("model")).trim(),
        api_key: String(data.get("api_key")),
        clear_api_key: data.get("clear_api_key") === "on"
      })
    });
    setLlmProviderStatus(status);
    notify("Active LLM provider configuration saved.");
  } catch (failure) {
    error.textContent = failure.message;
    error.hidden = false;
  } finally {
    save.disabled = false;
  }
});

document.querySelector("#remove-llm-provider").addEventListener("click", async () => {
  if (!window.confirm("Remove the active LLM provider and disable chat for all users?")) {
    return;
  }
  const button = document.querySelector("#remove-llm-provider");
  button.disabled = true;
  try {
    const status = await api("/v1/admin/llm-provider", { method: "DELETE" });
    document.querySelector("#llm-provider-form").reset();
    setLlmProviderStatus(status);
    notify("LLM provider removed; chat is disabled until setup is complete.");
  } catch (error) {
    notify(error.message, true);
  } finally {
    button.disabled = false;
  }
});

document.querySelector("#document-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  const form = event.currentTarget;
  const submit = document.querySelector("#save-document");
  const data = new FormData(form);
  submit.disabled = true;
  try {
    await api("/v1/rag/private/documents", {
      method: "POST",
      body: JSON.stringify({ title: data.get("title").trim(), text: data.get("text").trim() })
    });
    form.reset();
    notify("Document added to your private knowledge.");
    await loadDocuments();
  } catch (error) {
    notify(error.message, true);
  } finally {
    submit.disabled = false;
  }
});

document.querySelector("#refresh-documents").addEventListener("click", loadDocuments);

document.querySelector("#logout").addEventListener("click", async () => {
  try {
    await api("/v1/auth/logout", { method: "POST", body: "{}" });
  } catch (error) {
    notify(error.message, true);
  } finally {
    showLogin();
  }
});

loadTheme();
