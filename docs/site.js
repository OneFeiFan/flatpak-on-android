// The static page keeps all three command examples visible without JavaScript.
const menu = document.querySelector(".menu");
const menuIcon = menu.querySelector("img");
const nav = document.querySelector("#nav");
const menuImage = menuIcon.getAttribute("src");
function openMenu(open) {
  menu.setAttribute("aria-expanded", String(open));
  menuIcon.src = open ? menuImage.replace("menu.svg", "x.svg") : menuImage;
}
menu.addEventListener("click", () => openMenu(menu.getAttribute("aria-expanded") !== "true"));
nav.addEventListener("click", () => openMenu(false));
document.addEventListener("keydown", event => {
  if (event.key === "Escape" && menu.getAttribute("aria-expanded") === "true") {
    openMenu(false);
    menu.focus();
  }
});

const cn = document.documentElement.lang === "zh-CN";
const copy = document.querySelector(".copy");
const copyIcon = copy.querySelector("img");
const copyImage = copyIcon.getAttribute("src");
const status = copy.querySelector("span");
const label = status.textContent;
const tabs = Array.from(document.querySelectorAll(".tabs button"));
const panels = tabs.map(tab => document.getElementById(tab.getAttribute("aria-controls")));
let current = 0;
let timer;
function resetCopy() {
  window.clearTimeout(timer);
  status.textContent = label;
  copyIcon.src = copyImage;
}
function selectExample(index) {
  current = index;
  resetCopy();
  tabs.forEach((tab, i) => {
    tab.setAttribute("aria-selected", String(i === index));
    tab.tabIndex = i === index ? 0 : -1;
    panels[i].hidden = i !== index;
  });
}
tabs.forEach((tab, i) => {
  tab.addEventListener("click", () => selectExample(i));
  tab.addEventListener("keydown", event => {
    const targets = { ArrowLeft:(i + tabs.length - 1) % tabs.length, ArrowRight:(i + 1) % tabs.length,
                      Home:0, End:tabs.length - 1 };
    if (targets[event.key] === undefined) return;
    event.preventDefault();
    selectExample(targets[event.key]);
    tabs[current].focus();
  });
});

copy.addEventListener("click", async () => {
  const index = current;
  const code = panels[index].querySelector("code");
  const commands = Array.from(code.children, el => el.textContent).join("\n");
  resetCopy();
  try {
    await navigator.clipboard.writeText(commands);
    if (current !== index) return;
    status.textContent = cn ? "已复制" : "Copied";
    copyIcon.src = copyImage.replace("copy.svg", "check.svg");
  } catch {
    if (current !== index) return;
    const range = document.createRange();
    range.selectNodeContents(code);
    const selection = window.getSelection();
    selection.removeAllRanges();
    selection.addRange(range);
    status.textContent = cn ? "已选中，请手动复制" : "Selected, copy manually";
  }
  timer = window.setTimeout(resetCopy, 2100);
});

selectExample(0);
document.querySelector(".example-header").hidden = false;
menu.hidden = false;
document.documentElement.classList.add("js");
