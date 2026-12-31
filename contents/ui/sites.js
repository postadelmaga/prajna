/*
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

.pragma library

// Built-in chat services. `prop` is the configuration key that shows the
// site in the list of the + button; `icons` says which artwork exists:
// "all" styles, only the "colorful" one, or none. Shared by the widget and
// its settings.
const predefined = [
    { id: "chatgpt",     text: "ChatGPT",         url: "https://chatgpt.com",               prop: "showChatGPT",        icons: "all" },
    { id: "claude",      text: "Claude",          url: "https://claude.ai/new",             prop: "showClaude",         icons: "all" },
    { id: "google",      text: "Google Gemini",   url: "https://gemini.google.com/app",     prop: "showGoogleGemini",   icons: "all" },
    { id: "deepseek",    text: "DeepSeek",        url: "https://chat.deepseek.com",         prop: "showDeepSeek",       icons: "all" },
    { id: "duckduckgo",  text: "DuckDuckGo Chat", url: "https://duckduckgo.com/chat",       prop: "showDuckDuckGoChat", icons: "all" },
    { id: "copilot",     text: "Bing Copilot",    url: "https://copilot.microsoft.com/",    prop: "showBingCopilot",    icons: "all" },
    { id: "perplexity",  text: "Perplexity",      url: "https://www.perplexity.ai",         prop: "showPerplexity",     icons: "all" },
    { id: "grok",        text: "Grok",            url: "https://x.com/i/grok",              prop: "showGrok",           icons: "" },
    { id: "meta",        text: "Meta AI",         url: "https://www.meta.ai",               prop: "showMetaAI",         icons: "" },
    { id: "huggingface", text: "HuggingChat",     url: "https://huggingface.co/chat",       prop: "showHugginChat",     icons: "all" },
    { id: "t3",          text: "T3 Chat",         url: "https://t3.chat",                   prop: "showT3Chat",         icons: "all" },
    { id: "you",         text: "You",             url: "https://you.com/?chatMode=default", prop: "showYou",            icons: "all" },
    { id: "blackbox",    text: "BlackBox AI",     url: "https://www.blackbox.ai",           prop: "showBlackBox",       icons: "" },
    { id: "lobechat",    text: "LobeChat",        url: "https://lobechat.com/chat",         prop: "showLobeChat",       icons: "colorful" },
    { id: "bigagi",      text: "Big-AGI",         url: "https://get.big-agi.com",           prop: "showBigAGI",         icons: "colorful" }
];

// "https://www.example.com:8080/x" -> "example.com:8080"
function hostOf(url) {
    return (url || "").toString().replace(/^[a-z][a-z0-9+.-]*:\/\//i, "").split(/[/?#]/)[0].replace(/^www\./, "");
}

// The service a page belongs to, or undefined.
function siteFor(url, sites) {
    const host = hostOf(url);
    return host ? sites.find(s => hostOf(s.url) === host) : undefined;
}

// File of a service's icon in a style ("outlined", "filled", "colorful"),
// "" if there is none.
function iconFile(site, style, contrast) {
    if (!site || !site.icons || (site.icons === "colorful" && style !== "colorful"))
        return "";
    return "assets/" + style + "/" + site.id + (style === "colorful" ? "" : "-" + contrast) + ".svg";
}

// "Name|url,Name|url" (the customSites setting) -> [{text, url}]
function parseCustom(value) {
    return (value || "").split(",")
        .filter(s => s && s.includes("|"))
        .map(s => {
            const i = s.indexOf("|");
            return { text: s.substring(0, i), url: s.substring(i + 1) };
        })
        .filter(s => s.text && s.url);
}

// The separators are escaped in addresses (where %2C means the same).
function serializeCustom(list) {
    return list.map(s => s.text.replace(/[|,]/g, " ") + "|" + s.url.replace(/,/g, "%2C").replace(/\|/g, "%7C")).join(",");
}

function sanitizeUrl(url) {
    url = (url || "").trim();
    if (!url)
        return "";
    return /^[a-z][a-z0-9+.-]*:\/\//i.test(url) ? url : "https://" + url;
}

// ---- per-site permissions: ["https://host|kind|1", ...] (0 = blocked) ----

function originOf(url) {
    const m = /^([a-z][a-z0-9+.-]*:\/\/[^/?#]+)/i.exec((url || "").toString());
    return m ? m[1].toLowerCase() : "";
}

// true, false, or undefined when the user hasn't been asked yet
function savedPermission(list, origin, kind) {
    const prefix = origin + "|" + kind + "|";
    const entry = (list || []).find(e => e.startsWith(prefix));
    return entry === undefined ? undefined : entry.endsWith("|1");
}

function withPermission(list, origin, kind, allow) {
    const prefix = origin + "|" + kind + "|";
    return (list || []).filter(e => !e.startsWith(prefix)).concat([prefix + (allow ? "1" : "0")]);
}
