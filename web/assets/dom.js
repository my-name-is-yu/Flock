// @ts-check

/**
 * @template {keyof HTMLElementTagNameMap} K
 * @param {K} tag
 * @param {string} [className]
 * @param {string | null} [text]
 * @returns {HTMLElementTagNameMap[K]}
 */
export function node(tag, className, text) {
  const element = document.createElement(tag);
  if (className) element.className = className;
  if (text !== undefined && text !== null) element.textContent = text;
  return element;
}

/**
 * @param {HTMLElement} element
 * @param {string | null | undefined} html Rendered Markdown from the server, or nothing to show `plain`.
 * @param {string | null} [plain]
 */
export function setMessageBody(element, html, plain) {
  if (typeof html !== 'string') {
    element.textContent = plain ?? '';
    return;
  }
  element.classList.add('markdown-body');
  element.innerHTML = html;
  for (const link of element.querySelectorAll('a[href]')) {
    if (!(link instanceof HTMLAnchorElement)) continue;
    link.target = '_blank';
    link.rel = 'noopener noreferrer';
  }
}

/**
 * Ends a switch over a tagged union: tsc reports a missing case as an error here.
 * @param {never} value
 * @returns {never}
 */
export function assertNever(value) {
  throw new Error(`Unexpected value: ${JSON.stringify(value)}`);
}
