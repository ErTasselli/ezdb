// ============================================================================
//  app.cpp — ezdb Desktop: a graphical, relational database application.
//
//  Features:
//    - Tables with a primary key (id) and FOREIGN KEYS to other tables
//    - Referential integrity: invalid links are refused, referenced
//      records/tables cannot be deleted
//    - A SQL-like query console (SELECT with JOIN, INSERT, UPDATE, DELETE,
//      CREATE TABLE ... REFERENCES, DROP TABLE) — see ezsql.hpp
//    - A Schema view showing every table and its relationships
//
//  Build:   clang++ -std=c++17 app.cpp -o ezdb-app
//  Run:     ./ezdb-app            (then open http://localhost:8080)
// ============================================================================

#include "ezdb.hpp"
#include "ezsql.hpp"

#include <csignal>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Small text helpers
// ---------------------------------------------------------------------------

std::string urlDecode(const std::string& text) {
    std::string result;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '+') {
            result += ' ';
        } else if (text[i] == '%' && i + 2 < text.size()) {
            result += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            result += text[i];
        }
    }
    return result;
}

ezdb::Record parseFormBody(const std::string& body) {
    ezdb::Record values;
    std::stringstream stream(body);
    std::string pair;
    while (std::getline(stream, pair, '&')) {
        size_t equals = pair.find('=');
        if (equals == std::string::npos) continue;
        values[urlDecode(pair.substr(0, equals))] = urlDecode(pair.substr(equals + 1));
    }
    return values;
}

std::vector<std::string> splitPath(const std::string& path) {
    std::vector<std::string> parts;
    std::stringstream stream(path);
    std::string part;
    while (std::getline(stream, part, '/')) {
        if (!part.empty()) parts.push_back(part);
    }
    return parts;
}

std::string jsonEscape(const std::string& text) {
    std::string result;
    for (char c : text) {
        switch (c) {
            case '"':  result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\n': result += "\\n";  break;
            case '\r': result += "\\r";  break;
            case '\t': result += "\\t";  break;
            default:   result += c;
        }
    }
    return result;
}

std::string recordsToJson(const std::vector<ezdb::Record>& records,
                          const std::vector<std::string>& columns) {
    std::string json = "[";
    for (size_t r = 0; r < records.size(); ++r) {
        if (r > 0) json += ",";
        json += "{";
        for (size_t c = 0; c < columns.size(); ++c) {
            if (c > 0) json += ",";
            auto it = records[r].find(columns[c]);
            std::string value = (it != records[r].end()) ? it->second : "";
            json += "\"" + jsonEscape(columns[c]) + "\":\"" + jsonEscape(value) + "\"";
        }
        json += "}";
    }
    return json + "]";
}

// ---------------------------------------------------------------------------
// HTTP basics
// ---------------------------------------------------------------------------

struct HttpRequest {
    std::string method;
    std::string path;
    std::string body;
};

std::string httpResponse(const std::string& status,
                         const std::string& contentType,
                         const std::string& body) {
    std::ostringstream response;
    response << "HTTP/1.1 " << status << "\r\n"
             << "Content-Type: " << contentType << "; charset=utf-8\r\n"
             << "Content-Length: " << body.size() << "\r\n"
             << "Connection: close\r\n\r\n"
             << body;
    return response.str();
}

std::string jsonOk() { return httpResponse("200 OK", "application/json", "{\"ok\":true}"); }
std::string jsonError(const std::string& message) {
    return httpResponse("400 Bad Request", "application/json",
                        "{\"ok\":false,\"error\":\"" + jsonEscape(message) + "\"}");
}

HttpRequest readRequest(int connection) {
    std::string raw;
    char buffer[4096];
    while (raw.find("\r\n\r\n") == std::string::npos) {
        ssize_t bytes = recv(connection, buffer, sizeof(buffer), 0);
        if (bytes <= 0) break;
        raw.append(buffer, static_cast<size_t>(bytes));
    }

    HttpRequest request;
    std::istringstream headerStream(raw);
    headerStream >> request.method >> request.path;

    size_t bodyStart = raw.find("\r\n\r\n");
    size_t contentLength = 0;
    size_t lengthPos = raw.find("Content-Length:");
    if (lengthPos != std::string::npos) {
        contentLength = std::stoul(raw.substr(lengthPos + 15));
    }
    if (bodyStart != std::string::npos) {
        request.body = raw.substr(bodyStart + 4);
        while (request.body.size() < contentLength) {
            ssize_t bytes = recv(connection, buffer, sizeof(buffer), 0);
            if (bytes <= 0) break;
            request.body.append(buffer, static_cast<size_t>(bytes));
        }
    }
    return request;
}

// ---------------------------------------------------------------------------
// The graphical user interface (one HTML page, embedded in the program).
// ---------------------------------------------------------------------------
const char* HTML_PAGE = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ezdb Desktop</title>
<style>
  :root {
    --bg: #f4f5f7; --panel: #ffffff; --line: #e3e5e8;
    --text: #1c2430; --muted: #6b7280;
    --accent: #2563eb; --accent-soft: #eff4ff;
    --danger: #dc2626; --ok: #16a34a;
  }
  * { box-sizing: border-box; margin: 0; }
  body {
    font-family: -apple-system, "Segoe UI", Roboto, sans-serif;
    background: var(--bg); color: var(--text);
    display: flex; height: 100vh; overflow: hidden;
  }
  aside {
    width: 260px; background: var(--panel); border-right: 1px solid var(--line);
    display: flex; flex-direction: column; flex-shrink: 0;
  }
  .brand { padding: 18px 20px; font-size: 18px; font-weight: 700; border-bottom: 1px solid var(--line);
           cursor: pointer; user-select: none; }
  .brand span { color: var(--accent); }
  .nav { padding: 10px 10px 0 10px; }
  .section-title { font-size: 11px; text-transform: uppercase; letter-spacing: .06em;
                   color: var(--muted); padding: 14px 12px 6px; }
  .nav-item, .table-item {
    display: flex; justify-content: space-between; align-items: center;
    padding: 9px 12px; border-radius: 8px; cursor: pointer; margin-bottom: 3px;
    border: 1px solid transparent; font-size: 14px;
  }
  .nav-item:hover, .table-item:hover { background: var(--bg); }
  .nav-item.active, .table-item.active {
    background: var(--accent-soft); border-color: #c7d8fe; color: var(--accent); font-weight: 600;
  }
  .table-item .count { font-size: 12px; color: var(--muted); }
  .table-list { flex: 1; overflow-y: auto; padding: 0 10px; }
  .sidebar-bottom { padding: 12px; border-top: 1px solid var(--line); }
  main { flex: 1; overflow-y: auto; padding: 26px 30px; }
  .empty { color: var(--muted); margin-top: 40px; text-align: center; font-size: 15px; }
  .header-row { display: flex; justify-content: space-between; align-items: center; margin-bottom: 16px; }
  .header-row h1 { font-size: 22px; }
  .card { background: var(--panel); border: 1px solid var(--line); border-radius: 12px;
          padding: 18px 20px; margin-bottom: 18px; }
  .card h2 { font-size: 13px; margin-bottom: 12px; color: var(--muted);
             text-transform: uppercase; letter-spacing: .04em; }
  .form-grid { display: flex; flex-wrap: wrap; gap: 10px; align-items: flex-end; }
  .field { display: flex; flex-direction: column; gap: 4px; }
  .field label { font-size: 12px; color: var(--muted); }
  .field label .fk { color: var(--accent); font-weight: 600; }
  input[type=text], select, textarea {
    padding: 8px 10px; border: 1px solid var(--line); border-radius: 8px;
    font-size: 14px; background: var(--bg); color: var(--text);
  }
  input[type=text] { min-width: 130px; }
  select { min-width: 150px; }
  input:focus, select:focus, textarea:focus { outline: 2px solid var(--accent-soft); border-color: var(--accent); }
  button { padding: 9px 16px; border: none; border-radius: 8px; font-size: 14px;
           cursor: pointer; background: var(--accent); color: #fff; font-weight: 600; }
  button:hover { filter: brightness(1.08); }
  button.secondary { background: var(--bg); color: var(--text); border: 1px solid var(--line); }
  button.danger { background: transparent; color: var(--danger); border: 1px solid transparent; padding: 6px 10px; }
  button.danger:hover { background: #fef2f2; }
  button.small { padding: 6px 10px; font-size: 13px; }
  table { width: 100%; border-collapse: collapse; font-size: 14px; }
  th, td { text-align: left; padding: 9px 12px; border-bottom: 1px solid var(--line); }
  th { font-size: 12px; text-transform: uppercase; color: var(--muted); letter-spacing: .04em; }
  tr:hover td { background: var(--bg); }
  td.actions { text-align: right; white-space: nowrap; }
  .ref-label { color: var(--muted); font-size: 12px; }
  .drop-table { color: var(--danger); background: none; border: 1px solid #fecaca; }
  .drop-table:hover { background: #fef2f2; }
  /* SQL console */
  textarea.sql {
    width: 100%; min-height: 110px; resize: vertical;
    font-family: "SF Mono", Menlo, Consolas, monospace; font-size: 13.5px; line-height: 1.5;
  }
  .sql-message { margin-top: 10px; font-size: 14px; }
  .sql-message.ok { color: var(--ok); }
  .sql-message.error { color: var(--danger); }
  .hint { font-size: 12.5px; color: var(--muted); margin-top: 8px; line-height: 1.7; }
  .hint code { background: var(--bg); padding: 1px 6px; border-radius: 5px;
               font-family: "SF Mono", Menlo, monospace; font-size: 12px; cursor: pointer; }
  .hint code:hover { background: var(--accent-soft); color: var(--accent); }
  .result-wrap { overflow-x: auto; }
  /* Query Builder */
  .segmented { display: flex; gap: 6px; }
  .segmented button { background: var(--bg); color: var(--text); border: 1px solid var(--line); font-weight: 700; }
  .segmented button.active { background: var(--accent); color: #fff; border-color: var(--accent); }
  .qb-cond-row { display: flex; gap: 8px; align-items: center; margin-bottom: 8px; flex-wrap: wrap; }
  .qb-join-row { display: flex; gap: 10px; align-items: center; margin-bottom: 8px; }
  .qb-join-row code { background: var(--bg); padding: 2px 8px; border-radius: 6px;
                       font-family: "SF Mono", Menlo, monospace; font-size: 12px; }
  .qb-connector { width: 78px; font-weight: 700; color: var(--accent); }
  .qb-cond-row:first-child .qb-connector { visibility: hidden; }
  .qb-checkbox-list { display: flex; flex-wrap: wrap; gap: 8px 18px; }
  .qb-checkbox-list label { display: flex; align-items: center; gap: 6px; font-size: 13.5px; cursor: pointer; }
  .qb-sql-preview {
    background: #0f172a; color: #e2e8f0; font-family: "SF Mono", Menlo, Consolas, monospace;
    font-size: 12.5px; padding: 12px 14px; border-radius: 8px; white-space: pre-wrap; word-break: break-word;
  }
  /* Schema view */
  .schema-wrap { position: relative; background: var(--panel); border: 1px solid var(--line);
                 border-radius: 12px; padding: 40px; overflow: auto; }
  .schema-svg { position: absolute; top: 0; left: 0; pointer-events: none; overflow: visible; }
  .schema-grid { display: flex; flex-wrap: wrap; gap: 56px 72px; position: relative; z-index: 1; }
  .schema-card {
    background: var(--panel); border: 1.5px solid var(--line); border-radius: 12px;
    width: 230px; box-shadow: 0 1px 3px rgba(15,23,42,.05);
    transition: box-shadow .15s ease, border-color .15s ease, opacity .15s ease;
  }
  .schema-card.dim { opacity: .3; }
  .schema-card.highlight { border-color: var(--accent); box-shadow: 0 6px 20px rgba(37,99,235,.18); }
  .schema-card .title {
    background: var(--accent-soft); color: var(--accent); font-weight: 700; font-size: 14.5px;
    padding: 10px 14px; border-bottom: 1px solid var(--line); border-radius: 10.5px 10.5px 0 0;
  }
  .schema-card ul { list-style: none; padding: 4px 0; }
  .schema-card li {
    padding: 7px 14px; font-size: 13px; display: flex; gap: 8px; align-items: center;
    justify-content: space-between; position: relative;
  }
  .schema-card li.pk-row { background: #fffbeb; }
  .schema-card li .col-name { display: flex; align-items: center; gap: 6px; font-weight: 500; }
  .connector-dot {
    width: 9px; height: 9px; border-radius: 50%; background: var(--accent);
    border: 2px solid var(--panel); position: absolute; top: 50%; transform: translateY(-50%);
  }
  .connector-dot.left { left: -6px; }
  .connector-dot.right { right: -6px; }
  .badge { font-size: 10.5px; padding: 2px 7px; border-radius: 20px; font-weight: 700; white-space: nowrap; }
  .badge.pk { background: #fef9c3; color: #a16207; }
  .badge.fk { background: var(--accent-soft); color: var(--accent); }
  .schema-edge { fill: none; stroke: #a8b3c2; stroke-width: 1.6px; transition: stroke .15s, stroke-width .15s; }
  .schema-edge.highlight { stroke: var(--accent); stroke-width: 2.4px; }
  .schema-edge-label {
    font-size: 10.5px; font-weight: 700; fill: #94a3b8; font-family: -apple-system, sans-serif;
    transition: fill .15s;
  }
  .schema-edge-label.highlight { fill: var(--accent); }
  .schema-legend { display: flex; gap: 20px; margin-top: 14px; font-size: 12.5px; color: var(--muted); flex-wrap: wrap; }
  .schema-legend span { display: inline-flex; align-items: center; gap: 6px; }
  .mn-swatch {
    display: inline-block; width: 16px; height: 0; border-top: 2px dashed #a78bfa;
  }
  .schema-mn-edge { fill: none; stroke: #a78bfa; stroke-width: 1.8px; stroke-dasharray: 5 4;
                     transition: stroke .15s, stroke-width .15s; }
  .schema-mn-edge.highlight { stroke: #7c3aed; stroke-width: 2.6px; }
  .schema-mn-label {
    font-size: 10px; font-weight: 700; fill: #8b5cf6; font-family: -apple-system, sans-serif;
    transition: fill .15s;
  }
  .schema-mn-label.highlight { fill: #7c3aed; }
  /* Dragging a table card in the Schema view */
  .schema-card .title { cursor: grab; }
  .schema-card.dragging { cursor: grabbing; box-shadow: 0 12px 30px rgba(15,23,42,.22); z-index: 5; }
  .schema-card.dragging .title { cursor: grabbing; }
  /* Home page */
  .home-hero { padding: 4px 0 26px; }
  .home-hero h1 { font-size: 27px; margin-bottom: 8px; }
  .home-hero .tagline { color: var(--muted); font-size: 15px; }
  .home-actions {
    display: grid; grid-template-columns: repeat(auto-fit, minmax(190px, 1fr));
    gap: 14px; margin-bottom: 26px;
  }
  .home-action-card {
    background: var(--panel); border: 1px solid var(--line); border-radius: 12px;
    padding: 18px 20px; cursor: pointer; transition: transform .12s, box-shadow .12s, border-color .12s;
  }
  .home-action-card:hover {
    border-color: var(--accent); box-shadow: 0 8px 22px rgba(37,99,235,.14); transform: translateY(-2px);
  }
  .home-action-card .icon {
    width: 34px; height: 34px; border-radius: 9px; background: var(--accent-soft); color: var(--accent);
    display: flex; align-items: center; justify-content: center; font-size: 16px; margin-bottom: 12px;
  }
  .home-action-card h3 { font-size: 14.5px; margin-bottom: 4px; }
  .home-action-card p { font-size: 12.5px; color: var(--muted); line-height: 1.5; }
  .home-stats { display: flex; gap: 14px; margin-bottom: 26px; flex-wrap: wrap; }
  .home-stat { background: var(--panel); border: 1px solid var(--line); border-radius: 12px;
               padding: 14px 22px; flex: 1; min-width: 130px; }
  .home-stat .value { font-size: 25px; font-weight: 800; line-height: 1.2; }
  .home-stat .label { font-size: 11.5px; color: var(--muted); text-transform: uppercase; letter-spacing: .05em; }
  .home-section-title { font-size: 13px; text-transform: uppercase; letter-spacing: .04em;
                         color: var(--muted); margin-bottom: 12px; }
  .home-tables-grid { display: grid; grid-template-columns: repeat(auto-fill, minmax(190px, 1fr)); gap: 12px; }
  .home-table-card {
    background: var(--panel); border: 1px solid var(--line); border-radius: 10px;
    padding: 14px 16px; cursor: pointer; transition: border-color .12s, box-shadow .12s;
  }
  .home-table-card:hover { border-color: var(--accent); box-shadow: 0 4px 14px rgba(37,99,235,.1); }
  .home-table-card .name { font-weight: 700; font-size: 14.5px; margin-bottom: 4px; }
  .home-table-card .meta { font-size: 12px; color: var(--muted); }
  /* New table form */
  .column-row { display: flex; gap: 10px; margin-bottom: 10px; align-items: center; }
  /* Custom dialog (replaces the native confirm()/alert(), which some
     embedded browsers block or silently auto-dismiss). */
  .dialog-overlay {
    position: fixed; inset: 0; background: rgba(15, 20, 30, .35);
    display: flex; align-items: center; justify-content: center; z-index: 1000;
  }
  .dialog-box {
    background: var(--panel); border-radius: 12px; padding: 20px 22px;
    width: 320px; box-shadow: 0 10px 40px rgba(0,0,0,.2);
  }
  .dialog-box p { font-size: 14.5px; line-height: 1.5; margin-bottom: 16px; }
  .dialog-actions { display: flex; justify-content: flex-end; gap: 8px; }
</style>
</head>
<body>

<aside>
  <div class="brand" onclick="showHome()">ez<span>db</span> Desktop</div>
  <div class="nav">
    <div class="nav-item" id="nav-sql" onclick="showSql()"><span>&#9654;&nbsp; SQL Console</span></div>
    <div class="nav-item" id="nav-qb" onclick="showQueryBuilder()"><span>&#9636;&nbsp; Query Builder</span></div>
    <div class="nav-item" id="nav-schema" onclick="showSchema()"><span>&#9707;&nbsp; Schema</span></div>
  </div>
  <div class="section-title">Tables</div>
  <div class="table-list" id="tableList"></div>
  <div class="sidebar-bottom">
    <button style="width:100%" onclick="showNewTable()">+ New table</button>
  </div>
</aside>

<main id="main">
  <div class="empty">Loading&hellip;</div>
</main>

<script>
let tables = [];          // [{name, count, columns, fks:[{column, references}]}]
let currentTable = null;
let currentView = "home";
let editingId = null;
let lastSql = "";

async function api(method, url, bodyObject) {
  const options = { method };
  if (bodyObject) {
    options.headers = { "Content-Type": "application/x-www-form-urlencoded" };
    options.body = new URLSearchParams(bodyObject).toString();
  }
  const response = await fetch(url, options);
  return response.json();
}

function escapeHtml(text) {
  const div = document.createElement("div");
  div.textContent = text;
  return div.innerHTML;
}

// ---------------- Custom dialogs ----------------
// Some embedded browsers block or silently auto-cancel the native
// confirm()/alert() popups, which makes buttons look broken. These two
// helpers draw the same kind of dialog directly inside the page instead.
function confirmDialog(message) {
  return new Promise(resolve => {
    const overlay = document.createElement("div");
    overlay.className = "dialog-overlay";
    overlay.innerHTML = `<div class="dialog-box"><p>${escapeHtml(message)}</p>
      <div class="dialog-actions">
        <button class="secondary" data-choice="cancel">Cancel</button>
        <button class="danger" style="background:var(--danger);color:#fff" data-choice="ok">Delete</button>
      </div></div>`;
    overlay.addEventListener("click", e => {
      if (e.target === overlay) { overlay.remove(); resolve(false); return; }
      const choice = e.target.dataset.choice;
      if (choice) { overlay.remove(); resolve(choice === "ok"); }
    });
    document.body.appendChild(overlay);
  });
}

function alertDialog(message) {
  return new Promise(resolve => {
    const overlay = document.createElement("div");
    overlay.className = "dialog-overlay";
    overlay.innerHTML = `<div class="dialog-box"><p>${escapeHtml(message)}</p>
      <div class="dialog-actions"><button data-choice="ok">OK</button></div></div>`;
    overlay.addEventListener("click", e => {
      if (e.target === overlay || e.target.dataset.choice === "ok") {
        overlay.remove(); resolve();
      }
    });
    document.body.appendChild(overlay);
  });
}

// ---------------- Sidebar ----------------
async function loadTables() {
  tables = await api("GET", "/api/tables");
  const list = document.getElementById("tableList");
  list.innerHTML = "";
  for (const t of tables) {
    const item = document.createElement("div");
    item.className = "table-item" +
      (currentView === "table" && t.name === currentTable ? " active" : "");
    item.innerHTML = `<span>${escapeHtml(t.name)}</span><span class="count">${t.count}</span>`;
    item.onclick = () => selectTable(t.name);
    list.appendChild(item);
  }
  document.getElementById("nav-sql").className =
    "nav-item" + (currentView === "sql" ? " active" : "");
  document.getElementById("nav-qb").className =
    "nav-item" + (currentView === "qb" ? " active" : "");
  document.getElementById("nav-schema").className =
    "nav-item" + (currentView === "schema" ? " active" : "");
}

// ---------------- Home page ----------------
function showHome() {
  currentView = "home"; currentTable = null;
  loadTables().then(() => {
    const totalRecords = tables.reduce((sum, t) => sum + t.count, 0);
    const totalRelationships = tables.reduce((sum, t) => sum + (t.fks || []).length, 0);

    const actions = [
      { icon: "&#9654;", title: "SQL Console", desc: "Write and run SQL queries directly.", action: "showSql()" },
      { icon: "&#9636;", title: "Query Builder", desc: "Build queries by clicking, no SQL needed.", action: "showQueryBuilder()" },
      { icon: "&#9707;", title: "Schema", desc: "See how your tables are connected.", action: "showSchema()" },
      { icon: "&#10010;", title: "New Table", desc: "Create a table and define its columns.", action: "showNewTable()" },
    ].map(a => `
      <div class="home-action-card" onclick="${a.action}">
        <div class="icon">${a.icon}</div>
        <h3>${a.title}</h3>
        <p>${a.desc}</p>
      </div>`).join("");

    const tableCards = tables.map(t => {
      const fkCount = (t.fks || []).length;
      const relText = fkCount ? ` &middot; ${fkCount} relationship${fkCount === 1 ? "" : "s"}` : "";
      return `<div class="home-table-card" onclick="selectTable('${escapeHtml(t.name)}')">
        <div class="name">${escapeHtml(t.name)}</div>
        <div class="meta">${t.count} record${t.count === 1 ? "" : "s"}${relText}</div>
      </div>`;
    }).join("");

    document.getElementById("main").innerHTML = `
      <div class="home-hero">
        <h1>Welcome to ezdb Desktop</h1>
        <p class="tagline">A lightweight relational database you can see, click, and query &mdash; no setup required.</p>
      </div>
      <div class="home-actions">${actions}</div>
      ${tables.length ? `
        <div class="home-stats">
          <div class="home-stat"><div class="value">${tables.length}</div><div class="label">Tables</div></div>
          <div class="home-stat"><div class="value">${totalRecords}</div><div class="label">Records</div></div>
          <div class="home-stat"><div class="value">${totalRelationships}</div><div class="label">Relationships</div></div>
        </div>
        <div class="home-section-title">Your tables</div>
        <div class="home-tables-grid">${tableCards}</div>`
      : '<div class="empty">No tables yet &mdash; click "New Table" above to create your first one.</div>'}`;
  });
}

// ---------------- Table browse view ----------------
async function selectTable(name) {
  currentTable = name; currentView = "table"; editingId = null;
  await loadTables();
  await renderTable();
}

function tableInfo(name) { return tables.find(t => t.name === name); }
function fkOf(info, column) { return (info.fks || []).find(f => f.column === column); }

// Human label for a referenced record: its first data column (or the id).
function labelOf(record, columns) {
  const first = columns.find(c => c !== "id");
  return first && record[first] ? record[first] : ("#" + record.id);
}

async function renderTable() {
  const info = tableInfo(currentTable);
  if (!info) return;
  const records = await api("GET", `/api/tables/${encodeURIComponent(currentTable)}/records`);
  const dataColumns = info.columns.filter(c => c !== "id");

  // For every foreign-key column, load the referenced table's records once,
  // to build the dropdown options and the "id · name" display labels.
  const fkData = {};
  for (const fk of (info.fks || [])) {
    const target = tableInfo(fk.references);
    const targetRecords = target
      ? await api("GET", `/api/tables/${encodeURIComponent(fk.references)}/records`) : [];
    const labels = {};
    for (const r of targetRecords) labels[r.id] = labelOf(r, target ? target.columns : ["id"]);
    fkData[fk.column] = { references: fk.references, records: targetRecords, labels };
  }

  const formFields = dataColumns.map(c => {
    const fk = fkData[c];
    if (fk) {
      const options = fk.records.map(r =>
        `<option value="${r.id}">${r.id} &middot; ${escapeHtml(fk.labels[r.id])}</option>`).join("");
      return `<div class="field">
        <label>${escapeHtml(c)} <span class="fk">&rarr; ${escapeHtml(fk.references)}</span></label>
        <select id="field_${c}"><option value="">(none)</option>${options}</select>
      </div>`;
    }
    return `<div class="field"><label>${escapeHtml(c)}</label>
      <input type="text" id="field_${c}"></div>`;
  }).join("");

  const headerCells = info.columns.map(c => `<th>${escapeHtml(c)}</th>`).join("");
  const rows = records.map(r => {
    const cells = info.columns.map(c => {
      let cell = escapeHtml(r[c] ?? "");
      const fk = fkData[c];
      if (fk && r[c] && fk.labels[r[c]] !== undefined) {
        cell += ` <span class="ref-label">&middot; ${escapeHtml(fk.labels[r[c]])}</span>`;
      }
      return `<td>${cell}</td>`;
    }).join("");
    return `<tr>${cells}<td class="actions">
      <button class="secondary small" onclick='startEdit(${JSON.stringify(r.id)})'>Edit</button>
      <button class="danger small" onclick='deleteRecord(${JSON.stringify(r.id)})'>Delete</button>
    </td></tr>`;
  }).join("");

  document.getElementById("main").innerHTML = `
    <div class="header-row">
      <h1>${escapeHtml(currentTable)}</h1>
      <button class="drop-table" onclick="dropTable('${escapeHtml(currentTable)}')">Delete table</button>
    </div>
    <div class="card">
      <h2 id="formTitle">Add a record</h2>
      <div class="form-grid">
        ${formFields}
        <button id="saveButton" onclick="saveRecord()">Add</button>
        <button class="secondary" id="cancelButton" onclick="cancelEdit()" style="display:none">Cancel</button>
      </div>
    </div>
    <div class="card">
      <h2>${records.length} record(s)</h2>
      <div class="result-wrap"><table>
        <thead><tr>${headerCells}<th></th></tr></thead>
        <tbody>${rows}</tbody>
      </table></div>
    </div>`;
}

function dataColumns() {
  return tableInfo(currentTable).columns.filter(c => c !== "id");
}

async function saveRecord() {
  const values = {};
  for (const c of dataColumns()) values[c] = document.getElementById("field_" + c).value;
  const base = `/api/tables/${encodeURIComponent(currentTable)}/records`;
  const result = (editingId === null)
    ? await api("POST", base, values)
    : await api("PUT", base + "/" + editingId, values);
  if (!result.ok) { await alertDialog(result.error); return; }
  editingId = null;
  await loadTables();
  await renderTable();
}

async function startEdit(id) {
  const records = await api("GET", `/api/tables/${encodeURIComponent(currentTable)}/records`);
  const record = records.find(r => r.id === id);
  if (!record) return;
  editingId = id;
  for (const c of dataColumns()) document.getElementById("field_" + c).value = record[c] ?? "";
  document.getElementById("formTitle").textContent = "Edit record " + id;
  document.getElementById("saveButton").textContent = "Save changes";
  document.getElementById("cancelButton").style.display = "";
}

function cancelEdit() { editingId = null; renderTable(); }

async function deleteRecord(id) {
  if (!(await confirmDialog("Delete record " + id + "?"))) return;
  const result = await api("DELETE",
    `/api/tables/${encodeURIComponent(currentTable)}/records/${id}`);
  if (!result.ok) { await alertDialog(result.error); return; }
  await loadTables();
  await renderTable();
}

async function dropTable(name) {
  if (!(await confirmDialog(`Delete the table "${name}" and ALL its records? This cannot be undone.`))) return;
  const result = await api("DELETE", "/api/tables/" + encodeURIComponent(name));
  if (!result.ok) { await alertDialog(result.error); return; }
  showHome();
}

// ---------------- New table view ----------------
function showNewTable() {
  currentView = "newtable"; currentTable = null;
  loadTables();
  document.getElementById("main").innerHTML = `
    <div class="header-row"><h1>New table</h1></div>
    <div class="card">
      <h2>Table name</h2>
      <input type="text" id="newTableName" placeholder="e.g. orders" style="min-width:260px">
    </div>
    <div class="card">
      <h2>Columns &nbsp;<span style="text-transform:none;font-weight:400">(the primary key "id" is added automatically)</span></h2>
      <div id="columnRows"></div>
      <button class="secondary small" onclick="addColumnRow()">+ Add column</button>
    </div>
    <button onclick="createTable()">Create table</button>`;
  addColumnRow();
  addColumnRow();
}

function addColumnRow() {
  const options = tables.map(t =>
    `<option value="${escapeHtml(t.name)}">&rarr; references ${escapeHtml(t.name)}</option>`).join("");
  const row = document.createElement("div");
  row.className = "column-row";
  row.innerHTML = `
    <input type="text" placeholder="Column name" class="col-name">
    <select class="col-ref" onchange="this.closest('.column-row').querySelector('.col-unique-wrap').style.display = this.value ? 'flex' : 'none'">
      <option value="">(normal column)</option>
      ${options}
    </select>
    <label class="col-unique-wrap" style="display:none;align-items:center;gap:5px;font-size:12.5px;color:var(--muted);white-space:nowrap">
      <input type="checkbox" class="col-unique"> one-to-one
    </label>
    <button class="danger small" onclick="this.parentElement.remove()">&times;</button>`;
  document.getElementById("columnRows").appendChild(row);
}

async function createTable() {
  const name = document.getElementById("newTableName").value.trim();
  const columns = [], fks = [];
  for (const row of document.querySelectorAll(".column-row")) {
    const columnName = row.querySelector(".col-name").value.trim();
    const reference = row.querySelector(".col-ref").value;
    const unique = row.querySelector(".col-unique").checked;
    if (!columnName) continue;
    columns.push(columnName);
    if (reference) fks.push(columnName + ":" + reference + (unique ? ":1" : ":0"));
  }
  if (!name || columns.length === 0) {
    await alertDialog("Please provide a table name and at least one column."); return;
  }
  const result = await api("POST", "/api/tables",
    { name, columns: columns.join(","), fks: fks.join(";") });
  if (!result.ok) { await alertDialog(result.error); return; }
  await loadTables();
  selectTable(name);
}

// ---------------- SQL console view ----------------
function showSql() {
  currentView = "sql"; currentTable = null;
  loadTables();
  document.getElementById("main").innerHTML = `
    <div class="header-row"><h1>SQL Console</h1></div>
    <div class="card">
      <textarea class="sql" id="sqlInput" spellcheck="false"
        placeholder="SELECT users.name, orders.total FROM orders JOIN users ON orders.user_id = users.id">${escapeHtml(lastSql)}</textarea>
      <div style="margin-top:10px; display:flex; gap:10px; align-items:center;">
        <button onclick="runQuery()">Run &nbsp;&#9654;</button>
        <span style="font-size:12px;color:var(--muted)">or press Ctrl+Enter</span>
      </div>
      <div class="hint">Click an example to try it:<br>
        <code onclick="useExample(this)">SELECT * FROM users</code>
        <code onclick="useExample(this)">SELECT name, age FROM users WHERE age >= 18 ORDER BY age DESC</code><br>
        <code onclick="useExample(this)">SELECT users.name, hobbies.hobby FROM hobbies JOIN users ON hobbies.user_id = users.id</code><br>
        <code onclick="useExample(this)">INSERT INTO users (name, age) VALUES ('Anna', 30)</code>
        <code onclick="useExample(this)">CREATE TABLE orders (total, user_id REFERENCES users)</code><br>
        <code onclick="useExample(this)">CREATE TABLE profiles (bio, user_id REFERENCES users UNIQUE)</code>
        <span class="ref-label">&larr; one-to-one</span><br>
        <code onclick="useExample(this)">CREATE TABLE enrollments (student_id REFERENCES students, course_id REFERENCES courses)</code>
        <span class="ref-label">&larr; many-to-many junction table</span><br>
        <code onclick="useExample(this)">SELECT students.name, courses.title FROM enrollments JOIN students ON enrollments.student_id = students.id JOIN courses ON enrollments.course_id = courses.id</code>
        <span class="ref-label">&larr; chained joins</span>
      </div>
      <div id="sqlMessage"></div>
    </div>
    <div class="card" id="sqlResults" style="display:none">
      <h2 id="sqlResultTitle">Results</h2>
      <div class="result-wrap" id="sqlResultGrid"></div>
    </div>`;
  const input = document.getElementById("sqlInput");
  input.focus();
  input.addEventListener("keydown", e => {
    if ((e.ctrlKey || e.metaKey) && e.key === "Enter") { e.preventDefault(); runQuery(); }
  });
}

function useExample(element) {
  document.getElementById("sqlInput").value = element.textContent;
  document.getElementById("sqlInput").focus();
}

async function runQuery() {
  const sql = document.getElementById("sqlInput").value.trim();
  if (!sql) return;
  lastSql = sql;
  const result = await api("POST", "/api/query", { sql });
  const message = document.getElementById("sqlMessage");
  const resultsCard = document.getElementById("sqlResults");

  if (!result.ok) {
    message.className = "sql-message error";
    message.textContent = "Error: " + result.error;
    resultsCard.style.display = "none";
    return;
  }
  message.className = "sql-message ok";
  message.textContent = result.message;
  await loadTables();  // counts may have changed

  if (result.columns && result.columns.length) {
    resultsCard.style.display = "";
    document.getElementById("sqlResultTitle").textContent =
      "Results (" + result.rows.length + " row(s))";
    const header = result.columns.map(c => `<th>${escapeHtml(c)}</th>`).join("");
    const rows = result.rows.map(r =>
      `<tr>${r.map(v => `<td>${escapeHtml(v)}</td>`).join("")}</tr>`).join("");
    document.getElementById("sqlResultGrid").innerHTML =
      `<table><thead><tr>${header}</tr></thead><tbody>${rows}</tbody></table>`;
  } else {
    resultsCard.style.display = "none";
  }
}

// ---------------- Query Builder ----------------
// Lets the user build SELECT / INSERT / UPDATE / DELETE statements with
// buttons, dropdowns and checkboxes instead of typing SQL. The generated
// SQL text is always shown, then sent to the same /api/query endpoint
// the SQL Console uses.
let qbAction = "SELECT";
let qbJoinChain = [];  // tables joined after the main one, for a SELECT query, in order

function showQueryBuilder() {
  currentView = "qb"; currentTable = null;
  qbJoinChain = [];
  loadTables().then(() => {
    document.getElementById("main").innerHTML = `
      <div class="header-row"><h1>Query Builder</h1></div>
      <div class="card">
        <h2>1. Choose an action</h2>
        <div class="segmented" id="qbActionButtons">
          ${["SELECT", "INSERT", "UPDATE", "DELETE"].map(a =>
            `<button class="${a === qbAction ? "" : "secondary"}" onclick="setQbAction('${a}')">${a}</button>`
          ).join("")}
        </div>
      </div>
      <div id="qbForm"></div>
      <div class="card">
        <h2>Generated SQL</h2>
        <div class="qb-sql-preview" id="qbPreview">&mdash;</div>
        <div style="margin-top:12px">
          <button onclick="runQueryBuilder()">Run &nbsp;&#9654;</button>
        </div>
        <div id="qbMessage"></div>
      </div>
      <div class="card" id="qbResults" style="display:none">
        <h2 id="qbResultTitle">Results</h2>
        <div class="result-wrap" id="qbResultGrid"></div>
      </div>`;
    renderQbForm();
  });
}

function setQbAction(action) {
  qbAction = action;
  qbJoinChain = [];
  document.querySelectorAll("#qbActionButtons button").forEach((button, i) => {
    button.className = (["SELECT", "INSERT", "UPDATE", "DELETE"][i] === action) ? "" : "secondary";
  });
  renderQbForm();
}

// Called when the user changes the main table — any previously chosen
// joins might not apply anymore, so the chain starts over.
function changeQbTable() {
  qbJoinChain = [];
  renderQbForm();
}

function qbTableOptions(selected) {
  return tables.map(t =>
    `<option value="${escapeHtml(t.name)}" ${t.name === selected ? "selected" : ""}>${escapeHtml(t.name)}</option>`
  ).join("");
}

function columnsOfTable(name) {
  const info = tableInfo(name);
  return info ? info.columns : [];
}

// Tables reachable from `mainTable` through a foreign key, in either direction.
function relatedTables(mainTable) {
  const info = tableInfo(mainTable);
  const outgoing = (info.fks || []).map(fk => fk.references);
  const incoming = tables.filter(t => (t.fks || []).some(fk => fk.references === mainTable)).map(t => t.name);
  return [...new Set([...outgoing, ...incoming])];
}

// The ON condition that links two related tables, e.g. "orders.user_id = users.id".
function findJoinCondition(mainTable, joinTable) {
  const mainFk = (tableInfo(mainTable).fks || []).find(fk => fk.references === joinTable);
  if (mainFk) return `${mainTable}.${mainFk.column} = ${joinTable}.id`;
  const joinFk = (tableInfo(joinTable).fks || []).find(fk => fk.references === mainTable);
  if (joinFk) return `${joinTable}.${joinFk.column} = ${mainTable}.id`;
  return null;
}

// A join condition against ANY of the tables already included so far — this
// is what makes chained joins possible (e.g. through a many-to-many
// junction table: students -> enrollments -> courses).
function findJoinConditionAmong(newTable, alreadyIncluded) {
  for (const existing of alreadyIncluded) {
    const condition = findJoinCondition(existing, newTable);
    if (condition) return condition;
  }
  return null;
}

// The tables that make up the current SELECT query so far.
function qbIncludedTables(mainTable) { return [mainTable, ...qbJoinChain]; }

// Tables one hop away from ANY table already in the query, not yet included —
// this is what lets you chain a join through a junction table for N:N data.
function availableJoinTargets(mainTable) {
  const included = new Set(qbIncludedTables(mainTable));
  const options = new Set();
  for (const name of included) {
    for (const candidate of relatedTables(name)) {
      if (!included.has(candidate)) options.add(candidate);
    }
  }
  return [...options];
}

function addJoinChain(tableName) {
  if (tableName) qbJoinChain.push(tableName);
  renderQbForm();
}

function removeJoinChain(index) {
  qbJoinChain.splice(index, 1);
  renderQbForm();
}

// Column references for a query: bare names while there is a single table,
// "table.column" once more tables are joined in (so names never clash).
function columnRefsMulti(tableNames) {
  if (tableNames.length === 1) return columnsOfTable(tableNames[0]);
  return tableNames.flatMap(t => columnsOfTable(t).map(c => `${t}.${c}`));
}

async function renderQbForm() {
  const container = document.getElementById("qbForm");
  if (!tables.length) {
    container.innerHTML = '<div class="card"><div class="empty">Create a table first.</div></div>';
    updateQbPreview();
    return;
  }
  const previousTable = document.getElementById("qbTable");
  const mainTable = (previousTable && tableInfo(previousTable.value)) ? previousTable.value : tables[0].name;

  if (qbAction === "SELECT")      container.innerHTML = renderSelectForm(mainTable);
  else if (qbAction === "INSERT") container.innerHTML = await renderInsertForm(mainTable);
  else if (qbAction === "UPDATE") container.innerHTML = renderUpdateForm(mainTable);
  else                             container.innerHTML = renderDeleteForm(mainTable);

  updateQbPreview();
}

function renderConditionRow(columnOptions) {
  const options = columnOptions.map(c => `<option value="${escapeHtml(c)}">${escapeHtml(c)}</option>`).join("");
  return `<div class="qb-cond-row">
    <select class="qb-connector" onchange="updateQbPreview()">
      <option value="AND">AND</option><option value="OR">OR</option>
    </select>
    <select class="qb-cond-col" onchange="updateQbPreview()">${options}</select>
    <select class="qb-cond-op" onchange="updateQbPreview()">
      <option value="=">=</option><option value="!=">&ne;</option>
      <option value="<">&lt;</option><option value="<=">&le;</option>
      <option value=">">&gt;</option><option value=">=">&ge;</option>
    </select>
    <input type="text" class="qb-cond-val" placeholder="value" oninput="updateQbPreview()">
    <button class="danger small" onclick="this.closest('.qb-cond-row').remove(); updateQbPreview()">&times;</button>
  </div>`;
}

function addQbCondition(containerId) {
  const mainTable = document.getElementById("qbTable").value;
  const cols = (qbAction === "SELECT")
    ? columnRefsMulti(qbIncludedTables(mainTable))
    : columnsOfTable(mainTable);
  document.getElementById(containerId).insertAdjacentHTML("beforeend", renderConditionRow(cols));
  updateQbPreview();
}

function renderSetRow(columnOptions) {
  const options = columnOptions.map(c => `<option value="${escapeHtml(c)}">${escapeHtml(c)}</option>`).join("");
  return `<div class="qb-cond-row">
    <select class="qb-set-col" onchange="updateQbPreview()">${options}</select>
    <span style="color:var(--muted)">=</span>
    <input type="text" class="qb-set-val" placeholder="new value" oninput="updateQbPreview()">
    <button class="danger small" onclick="this.closest('.qb-cond-row').remove(); updateQbPreview()">&times;</button>
  </div>`;
}

function addQbSetField() {
  const mainTable = document.getElementById("qbTable").value;
  document.getElementById("qbSetRows").insertAdjacentHTML(
    "beforeend", renderSetRow(columnsOfTable(mainTable).filter(c => c !== "id")));
  updateQbPreview();
}

function renderSelectForm(mainTable) {
  const included = qbIncludedTables(mainTable);
  const cols = columnRefsMulti(included);
  const availableTargets = availableJoinTargets(mainTable);

  const joinRowsHtml = qbJoinChain.map((joinTable, i) => {
    const priorTables = [mainTable, ...qbJoinChain.slice(0, i)];
    const condition = findJoinConditionAmong(joinTable, priorTables);
    return `<div class="qb-join-row">
      <span class="badge fk">JOIN ${escapeHtml(joinTable)}</span>
      <code>${escapeHtml(condition || "?")}</code>
      <button class="danger small" onclick="removeJoinChain(${i})">&times;</button>
    </div>`;
  }).join("");

  const addJoinControl = availableTargets.length ? `
    <div class="form-grid" style="margin-top:${qbJoinChain.length ? "10px" : "0"}">
      <select id="qbJoinPicker">
        <option value="">Choose a table&hellip;</option>
        ${availableTargets.map(name => `<option value="${escapeHtml(name)}">${escapeHtml(name)}</option>`).join("")}
      </select>
      <button class="secondary small" onclick="addJoinChain(document.getElementById('qbJoinPicker').value)">+ Add join</button>
    </div>` : (qbJoinChain.length ? "" : '<div class="hint">This table has no foreign-key relationship with another table.</div>');

  const columnCheckboxes = cols.map(value =>
    `<label><input type="checkbox" class="qb-select-col" value="${escapeHtml(value)}" checked
       onchange="updateQbPreview()"> ${escapeHtml(value)}</label>`
  ).join("");

  return `
    <div class="card">
      <h2>2. From table</h2>
      <div class="field"><label>Table</label>
        <select id="qbTable" onchange="changeQbTable()">${qbTableOptions(mainTable)}</select>
      </div>
    </div>
    <div class="card">
      <h2>3. Joins (optional)</h2>
      <div class="hint" style="margin:0 0 10px">Chain joins through a junction table to query many-to-many data.</div>
      ${joinRowsHtml}
      ${addJoinControl}
    </div>
    <div class="card">
      <h2>4. Columns to show</h2>
      <div class="qb-checkbox-list">${columnCheckboxes}</div>
    </div>
    <div class="card">
      <h2>5. Filters (WHERE)</h2>
      <div id="qbWhereRows">${renderConditionRow(cols)}</div>
      <button class="secondary small" onclick="addQbCondition('qbWhereRows')">+ Add condition</button>
    </div>
    <div class="card">
      <h2>6. Sort &amp; limit</h2>
      <div class="form-grid">
        <div class="field"><label>Order by</label>
          <select id="qbOrderCol" onchange="updateQbPreview()">
            <option value="">(none)</option>
            ${cols.map(value => `<option value="${escapeHtml(value)}">${escapeHtml(value)}</option>`).join("")}
          </select>
        </div>
        <div class="field"><label>Direction</label>
          <select id="qbOrderDir" onchange="updateQbPreview()">
            <option value="ASC">Ascending</option><option value="DESC">Descending</option>
          </select>
        </div>
        <div class="field"><label>Limit</label>
          <input type="text" id="qbLimit" placeholder="e.g. 10" oninput="updateQbPreview()">
        </div>
      </div>
    </div>`;
}

async function renderInsertForm(mainTable) {
  const info = tableInfo(mainTable);
  const dataColumns = info.columns.filter(c => c !== "id");
  const fields = [];
  for (const c of dataColumns) {
    const fk = fkOf(info, c);
    if (fk) {
      const targetRecords = await api("GET", `/api/tables/${encodeURIComponent(fk.references)}/records`);
      const targetInfo = tableInfo(fk.references);
      const options = targetRecords.map(r =>
        `<option value="${escapeHtml(r.id)}">${escapeHtml(r.id)} &middot; ${escapeHtml(labelOf(r, targetInfo ? targetInfo.columns : ["id"]))}</option>`
      ).join("");
      fields.push(`<div class="field"><label>${escapeHtml(c)} <span class="fk">&rarr; ${escapeHtml(fk.references)}</span></label>
        <select class="qb-insert-field" data-col="${escapeHtml(c)}" onchange="updateQbPreview()">
          <option value="">(none)</option>${options}
        </select></div>`);
    } else {
      fields.push(`<div class="field"><label>${escapeHtml(c)}</label>
        <input type="text" class="qb-insert-field" data-col="${escapeHtml(c)}" oninput="updateQbPreview()"></div>`);
    }
  }
  return `
    <div class="card">
      <h2>2. Into table</h2>
      <div class="field"><label>Table</label>
        <select id="qbTable" onchange="changeQbTable()">${qbTableOptions(mainTable)}</select>
      </div>
    </div>
    <div class="card">
      <h2>3. Values</h2>
      <div class="form-grid">${fields.join("")}</div>
    </div>`;
}

function renderUpdateForm(mainTable) {
  const cols = columnsOfTable(mainTable).filter(c => c !== "id");
  return `
    <div class="card">
      <h2>2. Table</h2>
      <div class="field"><label>Table</label>
        <select id="qbTable" onchange="changeQbTable()">${qbTableOptions(mainTable)}</select>
      </div>
    </div>
    <div class="card">
      <h2>3. Set values</h2>
      <div id="qbSetRows">${renderSetRow(cols)}</div>
      <button class="secondary small" onclick="addQbSetField()">+ Add field</button>
    </div>
    <div class="card">
      <h2>4. Filters (WHERE)</h2>
      <div id="qbWhereRows">${renderConditionRow(columnsOfTable(mainTable))}</div>
      <button class="secondary small" onclick="addQbCondition('qbWhereRows')">+ Add condition</button>
    </div>`;
}

function renderDeleteForm(mainTable) {
  return `
    <div class="card">
      <h2>2. Table</h2>
      <div class="field"><label>Table</label>
        <select id="qbTable" onchange="changeQbTable()">${qbTableOptions(mainTable)}</select>
      </div>
    </div>
    <div class="card">
      <h2>3. Filters (WHERE)</h2>
      <div id="qbWhereRows">${renderConditionRow(columnsOfTable(mainTable))}</div>
      <button class="secondary small" onclick="addQbCondition('qbWhereRows')">+ Add condition</button>
      <div class="hint">Leave empty to delete every record in the table (careful!).</div>
    </div>`;
}

function sqlLiteral(value) { return "'" + String(value).replace(/'/g, "''") + "'"; }

function collectWhereClause() {
  const rows = document.querySelectorAll("#qbWhereRows .qb-cond-row");
  let clause = "";
  rows.forEach((row, i) => {
    const col = row.querySelector(".qb-cond-col").value;
    const op = row.querySelector(".qb-cond-op").value;
    const val = row.querySelector(".qb-cond-val").value;
    if (!col || val === "") return;
    const connector = i === 0 ? "" : row.querySelector(".qb-connector").value + " ";
    clause += (clause ? " " : "") + connector + col + " " + op + " " + sqlLiteral(val);
  });
  return clause;
}

function buildQbSql() {
  const tableSelect = document.getElementById("qbTable");
  if (!tableSelect) return "";
  const mainTable = tableSelect.value;

  if (qbAction === "SELECT") {
    const checked = Array.from(document.querySelectorAll(".qb-select-col:checked")).map(cb => cb.value);
    let sql = `SELECT ${checked.length ? checked.join(", ") : "*"} FROM ${mainTable}`;
    const includedSoFar = [mainTable];
    for (const joinTable of qbJoinChain) {
      const condition = findJoinConditionAmong(joinTable, includedSoFar);
      if (condition) sql += ` JOIN ${joinTable} ON ${condition}`;
      includedSoFar.push(joinTable);
    }
    const where = collectWhereClause();
    if (where) sql += ` WHERE ${where}`;
    const orderCol = document.getElementById("qbOrderCol").value;
    if (orderCol) sql += ` ORDER BY ${orderCol} ${document.getElementById("qbOrderDir").value}`;
    const limit = document.getElementById("qbLimit").value.trim();
    if (limit) sql += ` LIMIT ${limit}`;
    return sql;
  }

  if (qbAction === "INSERT") {
    const fields = Array.from(document.querySelectorAll(".qb-insert-field"))
      .map(el => ({ col: el.dataset.col, val: el.value })).filter(f => f.val !== "");
    if (!fields.length) return "";
    return `INSERT INTO ${mainTable} (${fields.map(f => f.col).join(", ")}) `
         + `VALUES (${fields.map(f => sqlLiteral(f.val)).join(", ")})`;
  }

  if (qbAction === "UPDATE") {
    const sets = Array.from(document.querySelectorAll("#qbSetRows .qb-cond-row")).map(row => ({
      col: row.querySelector(".qb-set-col").value, val: row.querySelector(".qb-set-val").value
    })).filter(f => f.val !== "");
    if (!sets.length) return "";
    let sql = `UPDATE ${mainTable} SET ` + sets.map(f => `${f.col} = ${sqlLiteral(f.val)}`).join(", ");
    const where = collectWhereClause();
    if (where) sql += ` WHERE ${where}`;
    return sql;
  }

  // DELETE
  let sql = `DELETE FROM ${mainTable}`;
  const where = collectWhereClause();
  if (where) sql += ` WHERE ${where}`;
  return sql;
}

function updateQbPreview() {
  const preview = document.getElementById("qbPreview");
  if (!preview) return;
  preview.textContent = buildQbSql() || "—";
}

async function runQueryBuilder() {
  const sql = buildQbSql();
  const message = document.getElementById("qbMessage");
  const resultsCard = document.getElementById("qbResults");
  if (!sql) {
    message.className = "sql-message error";
    message.textContent = "Fill in the form before running the query.";
    resultsCard.style.display = "none";
    return;
  }
  const result = await api("POST", "/api/query", { sql });
  if (!result.ok) {
    message.className = "sql-message error";
    message.textContent = "Error: " + result.error;
    resultsCard.style.display = "none";
    return;
  }
  message.className = "sql-message ok";
  message.textContent = result.message;
  await loadTables();

  if (result.columns && result.columns.length) {
    resultsCard.style.display = "";
    document.getElementById("qbResultTitle").textContent = "Results (" + result.rows.length + " row(s))";
    const header = result.columns.map(c => `<th>${escapeHtml(c)}</th>`).join("");
    const rows = result.rows.map(r =>
      `<tr>${r.map(v => `<td>${escapeHtml(v)}</td>`).join("")}</tr>`).join("");
    document.getElementById("qbResultGrid").innerHTML =
      `<table><thead><tr>${header}</tr></thead><tbody>${rows}</tbody></table>`;
  } else {
    resultsCard.style.display = "none";
  }
  await renderQbForm();
}

// ---------------- Schema view ----------------
// A proper entity-relationship diagram: one card per table, with primary
// and foreign keys marked, and curved arrows drawn between them showing
// which tables are linked and in which direction (1-to-many).
function schemaEdges() {
  const edges = [];
  for (const t of tables) {
    for (const fk of (t.fks || [])) {
      edges.push({ child: t.name, column: fk.column, parent: fk.references, unique: !!fk.unique });
    }
  }
  return edges;
}

function isSchemaConnected(a, b) {
  return schemaEdges().some(e => (e.child === a && e.parent === b) || (e.child === b && e.parent === a));
}

// A table acts as a many-to-many junction between two other tables when it
// has two (non one-to-one) foreign keys pointing at two different tables —
// e.g. "enrollments" linking "students" and "courses". This finds every
// such pair so the diagram can draw a direct N:N line between them.
function manyToManyPairs() {
  const seen = new Set();
  const pairs = [];
  for (const t of tables) {
    const targets = [...new Set((t.fks || []).filter(fk => !fk.unique).map(fk => fk.references))];
    for (let i = 0; i < targets.length; i++) {
      for (let j = i + 1; j < targets.length; j++) {
        const key = [targets[i], targets[j]].sort().join("|");
        if (seen.has(key)) continue;
        seen.add(key);
        pairs.push({ a: targets[i], b: targets[j], via: t.name });
      }
    }
  }
  return pairs;
}

function showSchema() {
  currentView = "schema"; currentTable = null;
  loadTables().then(() => {
    const edges = schemaEdges();
    const referencedTables = new Set(edges.map(e => e.parent));

    const cardsHtml = tables.map(t => {
      const fkByColumn = {};
      for (const fk of (t.fks || [])) fkByColumn[fk.column] = fk.references;
      const items = t.columns.map(c => {
        const isPrimaryKey = c === "id";
        const referencesTable = fkByColumn[c];
        const badge = isPrimaryKey
          ? '<span class="badge pk">PK</span>'
          : (referencesTable ? `<span class="badge fk">FK &rarr; ${escapeHtml(referencesTable)}</span>` : "");
        // Both dots are added whenever this row takes part in a relationship —
        // the diagram picks whichever side actually faces the other table
        // once every card's position on screen is known (see drawSchemaEdges).
        const needsDots = (isPrimaryKey && referencedTables.has(t.name)) || !!referencesTable;
        const dots = needsDots
          ? '<span class="connector-dot left"></span><span class="connector-dot right"></span>' : "";
        return `<li data-table="${escapeHtml(t.name)}" data-col="${escapeHtml(c)}" class="${isPrimaryKey ? "pk-row" : ""}">
          ${dots}<span class="col-name">${escapeHtml(c)}</span>${badge}
        </li>`;
      }).join("");
      return `<div class="schema-card" data-table="${escapeHtml(t.name)}"
                onmouseenter="highlightSchema('${escapeHtml(t.name)}')" onmouseleave="clearSchemaHighlight()">
        <div class="title">${escapeHtml(t.name)}</div>
        <ul>${items}</ul>
      </div>`;
    }).join("");

    document.getElementById("main").innerHTML = `
      <div class="header-row"><h1>Schema</h1></div>
      ${tables.length ? `
        <div class="schema-wrap" id="schemaWrap">
          <svg id="schemaSvg" class="schema-svg"></svg>
          <div class="schema-grid" id="schemaGrid">${cardsHtml}</div>
        </div>
        <div class="schema-legend">
          <span><span class="badge pk">PK</span> primary key (the record's unique id)</span>
          <span><span class="badge fk">FK</span> foreign key (a link to another table)</span>
          <span>1&mdash;N one-to-many &nbsp;&middot;&nbsp; 1&mdash;1 one-to-one &nbsp;&middot;&nbsp;
            <span class="mn-swatch"></span> N&mdash;N many-to-many (via a junction table)</span>
          <span>Hover a table to highlight its relationships &nbsp;&middot;&nbsp; drag a table to move it</span>
        </div>`
      : '<div class="empty">No tables yet — create one to see the schema.</div>'}`;

    if (tables.length) {
      freezeSchemaLayout();
      drawSchemaEdges();
    }
  });
}

// The cards start out laid out by CSS flex-wrap. To make them individually
// draggable, this measures where flex-wrap put each one, then switches them
// to absolute positioning at those exact coordinates — visually nothing
// moves, but every card can now be dragged freely afterward.
function freezeSchemaLayout() {
  const grid = document.getElementById("schemaGrid");
  const gridRect = grid.getBoundingClientRect();
  const placements = [];
  document.querySelectorAll(".schema-card[data-table]").forEach(card => {
    const r = card.getBoundingClientRect();
    placements.push({
      card, left: r.left - gridRect.left, top: r.top - gridRect.top, width: r.width
    });
  });
  grid.style.height = grid.scrollHeight + "px";
  grid.style.position = "relative";
  for (const p of placements) {
    p.card.style.position = "absolute";
    p.card.style.left = p.left + "px";
    p.card.style.top = p.top + "px";
    p.card.style.width = p.width + "px";
    const handle = p.card.querySelector(".title");
    handle.addEventListener("mousedown", startCardDrag);
  }
}

let schemaDrag = null;

function startCardDrag(e) {
  const card = e.currentTarget.closest(".schema-card");
  schemaDrag = { card, offsetX: e.clientX - card.offsetLeft, offsetY: e.clientY - card.offsetTop };
  card.classList.add("dragging");
  document.addEventListener("mousemove", onCardDrag);
  document.addEventListener("mouseup", endCardDrag);
  e.preventDefault();
}

function onCardDrag(e) {
  if (!schemaDrag) return;
  const grid = document.getElementById("schemaGrid");
  const left = Math.max(0, e.clientX - schemaDrag.offsetX);
  const top = Math.max(0, e.clientY - schemaDrag.offsetY);
  schemaDrag.card.style.left = left + "px";
  schemaDrag.card.style.top = top + "px";
  // Grow the canvas if the card is dragged past its current edge, so the
  // connecting lines and the scroll area keep up with it.
  const neededWidth = left + schemaDrag.card.offsetWidth + 40;
  const neededHeight = top + schemaDrag.card.offsetHeight + 40;
  if (neededWidth > grid.offsetWidth) grid.style.width = neededWidth + "px";
  if (neededHeight > grid.offsetHeight) grid.style.height = neededHeight + "px";
  drawSchemaEdges();
}

function endCardDrag() {
  if (schemaDrag) schemaDrag.card.classList.remove("dragging");
  schemaDrag = null;
  document.removeEventListener("mousemove", onCardDrag);
  document.removeEventListener("mouseup", endCardDrag);
}

function drawSchemaEdges() {
  const wrap = document.getElementById("schemaWrap");
  const svg = document.getElementById("schemaSvg");
  const wrapRect = wrap.getBoundingClientRect();
  svg.setAttribute("width", wrap.scrollWidth);
  svg.setAttribute("height", wrap.scrollHeight);

  const dotsByKey = {};
  document.querySelectorAll("#schemaGrid li[data-table]").forEach(li => {
    dotsByKey[li.dataset.table + "|" + li.dataset.col] = li;
  });
  // The horizontal center of each card, used below to decide which side of
  // a card (left or right) actually faces the other table in the layout.
  const cardCenterX = {};
  document.querySelectorAll(".schema-card[data-table]").forEach(card => {
    const r = card.getBoundingClientRect();
    cardCenterX[card.dataset.table] = r.left - wrapRect.left + r.width / 2;
  });
  const centerOf = el => {
    const r = el.getBoundingClientRect();
    return { x: r.left - wrapRect.left + r.width / 2, y: r.top - wrapRect.top + r.height / 2 };
  };

  let markup = `<defs>
    <marker id="schemaArrow" viewBox="0 0 10 10" refX="8" refY="5" markerWidth="7" markerHeight="7" orient="auto-start-reverse">
      <path d="M0,0 L10,5 L0,10 z" fill="#a8b3c2"></path>
    </marker>
  </defs>`;

  for (const edge of schemaEdges()) {
    const sourceLi = dotsByKey[edge.child + "|" + edge.column];
    const targetLi = dotsByKey[edge.parent + "|id"];
    if (!sourceLi || !targetLi) continue;

    // Attach to whichever side of each card actually faces the other table,
    // so the curve always bulges outward instead of doubling back on itself
    // (which is what caused ugly loops when a child card sits to the right
    // of its parent card in the flow-wrap layout).
    const sourceFacesRight = cardCenterX[edge.child] <= cardCenterX[edge.parent];
    const sourceDot = sourceLi.querySelector(sourceFacesRight ? ".connector-dot.right" : ".connector-dot.left");
    const targetDot = targetLi.querySelector(sourceFacesRight ? ".connector-dot.left" : ".connector-dot.right");
    if (!sourceDot || !targetDot) continue;

    const p1 = centerOf(sourceDot), p2 = centerOf(targetDot);
    const bend = Math.max(50, Math.min(140, Math.abs(p2.x - p1.x) / 3));
    const sign = sourceFacesRight ? 1 : -1;
    const d = `M ${p1.x} ${p1.y} C ${p1.x + sign * bend} ${p1.y}, ${p2.x - sign * bend} ${p2.y}, ${p2.x} ${p2.y}`;
    const sourceLabel = edge.unique ? "1" : "N";  // one-to-one columns show "1" on both ends

    const attrs = `data-child="${escapeHtml(edge.child)}" data-parent="${escapeHtml(edge.parent)}"`;
    markup += `<path class="schema-edge" ${attrs} d="${d}" marker-end="url(#schemaArrow)"></path>`;
    markup += `<text class="schema-edge-label" ${attrs} x="${p1.x + sign * 12}" y="${p1.y - 7}"
                 text-anchor="${sign > 0 ? "start" : "end"}">${sourceLabel}</text>`;
    markup += `<text class="schema-edge-label" ${attrs} x="${p2.x - sign * 12}" y="${p2.y - 7}"
                 text-anchor="${sign > 0 ? "end" : "start"}">1</text>`;
  }

  // Dashed arcs above the cards for many-to-many relationships (through a
  // junction table with two or more foreign keys to different tables).
  const titleByTable = {};
  document.querySelectorAll(".schema-card[data-table]").forEach(card => {
    titleByTable[card.dataset.table] = card.querySelector(".title");
  });
  for (const pair of manyToManyPairs()) {
    const titleA = titleByTable[pair.a], titleB = titleByTable[pair.b];
    if (!titleA || !titleB) continue;
    const ra = titleA.getBoundingClientRect(), rb = titleB.getBoundingClientRect();
    const pa = { x: ra.left - wrapRect.left + ra.width / 2, y: ra.top - wrapRect.top };
    const pb = { x: rb.left - wrapRect.left + rb.width / 2, y: rb.top - wrapRect.top };
    const archY = Math.min(pa.y, pb.y) - 26;
    const d = `M ${pa.x} ${pa.y} Q ${(pa.x + pb.x) / 2} ${archY}, ${pb.x} ${pb.y}`;

    const attrs = `data-a="${escapeHtml(pair.a)}" data-b="${escapeHtml(pair.b)}"`;
    markup += `<path class="schema-mn-edge" ${attrs} d="${d}"><title>Many-to-many via '${escapeHtml(pair.via)}'</title></path>`;
    markup += `<text class="schema-mn-label" ${attrs} x="${(pa.x + pb.x) / 2}" y="${archY + 4}"
                 text-anchor="middle">N&#8202;:&#8202;N</text>`;
  }

  svg.innerHTML = markup;
}

function highlightSchema(tableName) {
  const mnPartner = new Set(manyToManyPairs()
    .filter(p => p.a === tableName || p.b === tableName)
    .map(p => p.a === tableName ? p.b : p.a));
  document.querySelectorAll(".schema-card").forEach(card => {
    const name = card.dataset.table;
    card.classList.toggle("highlight", name === tableName);
    card.classList.toggle("dim", name !== tableName && !isSchemaConnected(name, tableName) && !mnPartner.has(name));
  });
  document.querySelectorAll(".schema-edge, .schema-edge-label").forEach(el => {
    el.classList.toggle("highlight", el.dataset.child === tableName || el.dataset.parent === tableName);
  });
  document.querySelectorAll(".schema-mn-edge, .schema-mn-label").forEach(el => {
    el.classList.toggle("highlight", el.dataset.a === tableName || el.dataset.b === tableName);
  });
}

function clearSchemaHighlight() {
  document.querySelectorAll(".schema-card").forEach(c => c.classList.remove("dim", "highlight"));
  document.querySelectorAll(".schema-edge, .schema-edge-label, .schema-mn-edge, .schema-mn-label")
    .forEach(e => e.classList.remove("highlight"));
}

window.addEventListener("resize", () => { if (currentView === "schema") drawSchemaEdges(); });

// Optional deep links, e.g. "?view=schema" or "?view=sql&sql=SELECT..."
(function openInitialView() {
  const params = new URLSearchParams(location.search);
  const view = params.get("view");
  if (view === "schema") { showSchema(); return; }
  if (view === "table" && params.get("table")) { selectTable(params.get("table")); return; }
  if (view === "qb") {
    showQueryBuilder();
    const table = params.get("table"), join = params.get("join");
    if (table) setTimeout(() => {
      const select = document.getElementById("qbTable");
      if (!select) return;
      select.value = table;
      changeQbTable();
      if (join) setTimeout(() => addJoinChain(join), 80);
    }, 150);
    return;
  }
  if (view === "sql") {
    showSql();
    const sql = params.get("sql");
    if (sql) setTimeout(() => {
      document.getElementById("sqlInput").value = sql;
      runQuery();
    }, 50);
    return;
  }
  showHome();
})();
</script>
</body>
</html>
)HTML";

// ---------------------------------------------------------------------------
// The router
// ---------------------------------------------------------------------------
std::string handleRequest(ezdb::Database& db, const HttpRequest& request) {
    // Deep links like "/?view=schema" carry a query string the router
    // itself doesn't need — only the page's own JavaScript reads it.
    std::string path = request.path;
    size_t queryPos = path.find('?');
    if (queryPos != std::string::npos) path = path.substr(0, queryPos);
    std::vector<std::string> parts = splitPath(path);

    // GET /  ->  the user interface
    if (request.method == "GET" && parts.empty()) {
        return httpResponse("200 OK", "text/html", HTML_PAGE);
    }

    // POST /api/query  ->  run a SQL-like query
    if (request.method == "POST" && parts.size() == 2 &&
        parts[0] == "api" && parts[1] == "query") {
        ezdb::Record form = parseFormBody(request.body);
        ezsql::QueryResult result = ezsql::execute(db, form["sql"]);
        if (!result.ok) return jsonError(result.error);

        std::string json = "{\"ok\":true,\"message\":\"" + jsonEscape(result.message)
                         + "\",\"columns\":[";
        for (size_t i = 0; i < result.columns.size(); ++i) {
            if (i > 0) json += ",";
            json += "\"" + jsonEscape(result.columns[i]) + "\"";
        }
        json += "],\"rows\":[";
        for (size_t r = 0; r < result.rows.size(); ++r) {
            if (r > 0) json += ",";
            json += "[";
            for (size_t c = 0; c < result.rows[r].size(); ++c) {
                if (c > 0) json += ",";
                json += "\"" + jsonEscape(result.rows[r][c]) + "\"";
            }
            json += "]";
        }
        json += "]}";
        return httpResponse("200 OK", "application/json", json);
    }

    if (parts.size() < 2 || parts[0] != "api" || parts[1] != "tables") {
        return httpResponse("404 Not Found", "application/json", "{\"ok\":false}");
    }

    // GET /api/tables  ->  tables with columns, counts and foreign keys
    if (request.method == "GET" && parts.size() == 2) {
        std::string json = "[";
        bool first = true;
        for (const std::string& name : db.tableNames()) {
            ezdb::Table* table = db.getTable(name);
            if (!first) json += ",";
            first = false;
            json += "{\"name\":\"" + jsonEscape(name) + "\",\"count\":"
                  + std::to_string(table->recordCount()) + ",\"columns\":[";
            for (size_t i = 0; i < table->columns().size(); ++i) {
                if (i > 0) json += ",";
                json += "\"" + jsonEscape(table->columns()[i]) + "\"";
            }
            json += "],\"fks\":[";
            for (size_t i = 0; i < table->foreignKeys().size(); ++i) {
                if (i > 0) json += ",";
                json += "{\"column\":\"" + jsonEscape(table->foreignKeys()[i].column)
                      + "\",\"references\":\"" + jsonEscape(table->foreignKeys()[i].referencesTable)
                      + "\",\"unique\":" + (table->foreignKeys()[i].unique ? "true" : "false") + "}";
            }
            json += "]}";
        }
        json += "]";
        return httpResponse("200 OK", "application/json", json);
    }

    // POST /api/tables  ->  create table (name, columns=a,b,c, fks=b:users;c:books)
    if (request.method == "POST" && parts.size() == 2) {
        ezdb::Record form = parseFormBody(request.body);
        std::string name = form["name"];

        std::vector<std::string> columns;
        std::stringstream columnStream(form["columns"]);
        std::string column;
        while (std::getline(columnStream, column, ',')) {
            while (!column.empty() && column.front() == ' ') column.erase(0, 1);
            while (!column.empty() && column.back() == ' ') column.pop_back();
            if (!column.empty() && column != "id") columns.push_back(column);
        }

        // fks format: "column:targetTable" or "column:targetTable:1" (1 = one-to-one)
        std::vector<ezdb::ForeignKey> foreignKeys;
        std::stringstream fkStream(form["fks"]);
        std::string fkEntry;
        while (std::getline(fkStream, fkEntry, ';')) {
            std::vector<std::string> parts;
            std::stringstream partStream(fkEntry);
            std::string part;
            while (std::getline(partStream, part, ':')) parts.push_back(part);
            if (parts.size() < 2) continue;
            ezdb::ForeignKey fk{parts[0], parts[1], parts.size() >= 3 && parts[2] == "1"};
            if (!db.getTable(fk.referencesTable)) {
                return jsonError("Cannot reference table '" + fk.referencesTable
                               + "': it does not exist.");
            }
            foreignKeys.push_back(fk);
        }

        if (name.empty() || columns.empty()) return jsonError("Table name and columns are required.");
        if (!db.createTable(name, columns, foreignKeys)) {
            return jsonError("A table with this name already exists.");
        }
        return jsonOk();
    }

    std::string tableName = urlDecode(parts[2]);

    // DELETE /api/tables/{name}  ->  drop table (refused while referenced)
    if (request.method == "DELETE" && parts.size() == 3) {
        std::string integrityError = db.checkTableNotReferenced(tableName);
        if (!integrityError.empty()) return jsonError(integrityError);
        if (!db.dropTable(tableName)) return jsonError("Table not found.");
        return jsonOk();
    }

    ezdb::Table* table = db.getTable(tableName);
    if (!table) return jsonError("Table not found.");

    // GET /api/tables/{name}/records
    if (request.method == "GET" && parts.size() == 4 && parts[3] == "records") {
        return httpResponse("200 OK", "application/json",
                            recordsToJson(table->selectAll(), table->columns()));
    }

    // POST /api/tables/{name}/records  (insert, with foreign-key check)
    if (request.method == "POST" && parts.size() == 4 && parts[3] == "records") {
        ezdb::Record values = parseFormBody(request.body);
        std::string integrityError = db.checkForeignKeys(*table, values);
        if (!integrityError.empty()) return jsonError(integrityError);
        table->insert(values);
        return jsonOk();
    }

    // PUT or DELETE /api/tables/{name}/records/{id}
    if (parts.size() == 5 && parts[3] == "records") {
        long id = std::stol(parts[4]);
        if (request.method == "PUT") {
            ezdb::Record values = parseFormBody(request.body);
            std::string integrityError = db.checkForeignKeys(*table, values, id);
            if (!integrityError.empty()) return jsonError(integrityError);
            if (!table->update(id, values)) return jsonError("Record not found.");
            return jsonOk();
        }
        if (request.method == "DELETE") {
            std::string integrityError = db.checkRecordNotReferenced(tableName, id);
            if (!integrityError.empty()) return jsonError(integrityError);
            if (!table->remove(id)) return jsonError("Record not found.");
            return jsonOk();
        }
    }

    return httpResponse("404 Not Found", "application/json", "{\"ok\":false}");
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main(int argc, char* argv[]) {
    std::string dataFolder = (argc > 1) ? argv[1] : "mydata";
    int port = (argc > 2) ? std::stoi(argv[2]) : 8080;

    ezdb::Database db(dataFolder);
    std::signal(SIGPIPE, SIG_IGN);

    int server = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<uint16_t>(port));

    if (bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        std::cerr << "Could not use port " << port
                  << ". Is another ezdb-app already running?\n";
        return 1;
    }
    listen(server, 16);

    std::cout << "ezdb Desktop (relational edition) is running!\n"
              << "  Data folder: " << db.folder().string() << "\n"
              << "  Open this address in your browser:  http://localhost:" << port << "\n"
              << "  Press Ctrl+C to stop.\n";

    while (true) {
        int connection = accept(server, nullptr, nullptr);
        if (connection < 0) continue;
        HttpRequest request = readRequest(connection);
        if (!request.method.empty()) {
            std::string response = handleRequest(db, request);
            send(connection, response.data(), response.size(), 0);
        }
        close(connection);
    }
}
