// the innermost unclosed call before pos: { name, arg (comma count) }; skips strings and // comments
export function callAt(text) {
  const stack = [];
  let quote = null;
  for (let i = 0; i < text.length; i++) {
    const c = text[i];
    if (quote) {
      if (c === '\\') i++;
      else if (c === quote) quote = null;
    } else if (c === '"' || c === "'" || c === '`') quote = c;
    else if (c === '/' && text[i + 1] === '/') i = text.indexOf('\n', i) < 0 ? text.length : text.indexOf('\n', i);
    else if (c === '(') stack.push({ name: /([\w$]+)\s*$/.exec(text.slice(Math.max(0, i - 40), i))?.[1], arg: 0 });
    else if (c === '[' || c === '{') stack.push({ arg: 0 });
    else if (c === ')' || c === ']' || c === '}') stack.pop();
    else if (c === ',' && stack.length) stack.at(-1).arg++;
  }
  return stack.at(-1);
}
