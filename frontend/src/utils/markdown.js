/**
 * 轻量 Markdown 渲染器（无第三方依赖，PS5 客户端专用）。
 * 支持：标题 #~###、无序/有序列表、粗体、斜体、行内 code、链接、段落、水平线。
 * 足够渲染 AI 打标生成的游戏介绍（intro_md）。
 */

function escapeHtml(text) {
  return String(text)
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;");
}

function renderInline(text) {
  let out = escapeHtml(text);
  // 行内 code
  out = out.replace(/`([^`]+)`/g, '<code class="md-code">$1</code>');
  // 粗体 **text**
  out = out.replace(/\*\*([^*]+)\*\*/g, "<strong>$1</strong>");
  // 斜体 *text*
  out = out.replace(/(^|[\s(])\*([^*\n]+)\*(?=[\s).,;:!?]|$)/g, "$1<em>$2</em>");
  // 链接 [text](url)（游戏介绍场景少见，简单处理）
  out = out.replace(
    /\[([^\]]+)\]\((https?:\/\/[^\s)]+)\)/g,
    '<a href="$2" target="_blank" rel="noopener">$1</a>',
  );
  return out;
}

export function renderMarkdown(source) {
  if (!source) return "";
  const lines = String(source).replace(/\r\n/g, "\n").split("\n");
  const blocks = [];
  let listBuf = [];
  let listType = ""; // "ul" | "ol"
  let paraBuf = [];

  const flushList = () => {
    if (!listBuf.length) return;
    const items = listBuf.map((li) => `<li>${renderInline(li)}</li>`).join("");
    blocks.push(`<${listType}>${items}</${listType}>`);
    listBuf = [];
    listType = "";
  };
  const flushPara = () => {
    if (!paraBuf.length) return;
    blocks.push(`<p>${renderInline(paraBuf.join(" "))}</p>`);
    paraBuf = [];
  };

  for (const rawLine of lines) {
    const line = rawLine.trimEnd();
    const trimmed = line.trim();

    if (!trimmed) {
      flushList();
      flushPara();
      continue;
    }

    // 标题
    const heading = trimmed.match(/^(#{1,4})\s+(.*)$/);
    if (heading) {
      flushList();
      flushPara();
      const level = Math.min(heading[1].length + 1, 5); // h2~h5，避免占用页面 h1
      blocks.push(`<h${level} class="md-h">${renderInline(heading[2])}</h${level}>`);
      continue;
    }

    // 水平线
    if (/^(-{3,}|\*{3,}|_{3,})$/.test(trimmed)) {
      flushList();
      flushPara();
      blocks.push('<hr class="md-hr" />');
      continue;
    }

    // 无序列表
    const ul = trimmed.match(/^[-*+]\s+(.*)$/);
    if (ul) {
      flushPara();
      if (listType && listType !== "ul") flushList();
      listType = "ul";
      listBuf.push(ul[1]);
      continue;
    }

    // 有序列表
    const ol = trimmed.match(/^\d+[.)]\s+(.*)$/);
    if (ol) {
      flushPara();
      if (listType && listType !== "ol") flushList();
      listType = "ol";
      listBuf.push(ol[1]);
      continue;
    }

    // 普通段落行
    flushList();
    paraBuf.push(trimmed);
  }
  flushList();
  flushPara();
  return blocks.join("\n");
}
