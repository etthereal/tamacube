// The page's tabs: Home (update, install, your ROMs) and Simulate multiplayer. The connection is shared by both. The chosen tab is
// kept in the address (#multiplayer), so a reload or a link comes back to it.
const tabs = [...document.querySelectorAll('[role="tab"]')];
const NAMES = { "tab-home": "home", "tab-dlc": "dlc", "tab-multiplayer": "multiplayer" };

function select(tab, focus = false) {
  for (const other of tabs) {
    const on = other === tab;
    other.setAttribute("aria-selected", String(on));
    other.tabIndex = on ? 0 : -1;
    document.getElementById(other.getAttribute("aria-controls")).hidden = !on;
  }
  if (focus) tab.focus();
  const name = NAMES[tab.id];
  history.replaceState(null, "", name === "home" ? location.pathname + location.search : "#" + name);
  window.dispatchEvent(new CustomEvent("tamacube:tab", { detail: name }));   // (the multiplayer tab gets the game ready when it opens)
}

for (const tab of tabs) {
  tab.addEventListener("click", () => select(tab));
  tab.addEventListener("keydown", (event) => {   // arrow keys move between the tabs
    const at = tabs.indexOf(tab);
    if (event.key === "ArrowRight") select(tabs[(at + 1) % tabs.length], true);
    else if (event.key === "ArrowLeft") select(tabs[(at + tabs.length - 1) % tabs.length], true);
  });
}

const wanted = tabs.find((tab) => NAMES[tab.id] === location.hash.slice(1));
if (wanted) select(wanted);
