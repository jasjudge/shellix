hterm.defaultStorage = new lib.Storage.Memory();
window.onload = async function() {
    await lib.init();
    window.term = new hterm.Terminal();

    // make everything invisible so as to not be embarrassing
    term.getPrefs().set('background-color', 'transparent');
    term.getPrefs().set('foreground-color', 'transparent');
    term.getPrefs().set('cursor-color', 'transparent');

    term.getPrefs().set('terminal-encoding', 'iso-2022');
    term.getPrefs().set('enable-resize-status', false);
    term.getPrefs().set('copy-on-select', false);
    term.getPrefs().set('enable-clipboard-notice', false);
    term.getPrefs().set('user-css-text', termCss);
    term.getPrefs().set('screen-padding-size', 4);
    // Creating and preloading the <audio> element for this sometimes hangs WebKit on iOS 16 for some reason. Can be most easily reproduced by resetting a simulator and starting the app. System logs show Fig hanging while trying to do work.
    term.getPrefs().set('audible-bell-sound', '');

    term.onTerminalReady = onTerminalReady;
    term.decorate(document.getElementById('terminal'));
};

var termCss = `
x-screen {
    background: transparent !important;
    overflow: hidden !important;
    -webkit-tap-highlight-color: transparent;
}
x-row {
  text-rendering: optimizeLegibility;
  font-variant-ligatures: normal;
}
.uri-node {
  text-decoration: underline;
}
`;

function onTerminalReady() {

// Shorthand for JS -> native IPC
const native = new Proxy({}, {
    get(obj, prop) {
        return (...args) => {
            if (args.length == 0)
                args = null;
            else if (args.length == 1)
                args = args[0];
            webkit.messageHandlers[prop].postMessage(args);
        };
    },
});

// Functions for native -> JS
window.exports = {};

term.io.push();
term.reset();

let oldProps = {};
function syncProp(name, value) {
    if (oldProps[name] !== value)
        native.propUpdate(name, value);
    oldProps[name] = value;
}
let decoder = new TextDecoder();
exports.write = (data) => {
    term.io.writeUTF16(decoder.decode(lib.codec.stringToCodeUnitArray(data)));
    syncProp('applicationCursor', term.keyboard.applicationCursor);
    syncProp('bracketedPaste', term.options_.bracketedPaste);
    if (primaryScrollback !== null && term.scrollbackRows_.length > 200)
        realClearScrollback.call(term); // can't be reached, so don't let it grow
    syncScrollMode();
    if (scrollTimer !== null)
        sendScroll();
};
// Show earlier output again after the page was reloaded. The terminal's automatic answers to questions in it (like
// where the cursor is) were already sent the first time, so they're not sent again.
let replaying = false;
exports.replay = (data) => {
    replaying = true;
    try {
        exports.write(data);
    } finally {
        replaying = false;
    }
};
let collectedInput = null;
term.io.sendString = (data) => {
    if (replaying)
        return;
    if (collectedInput !== null)
        collectedInput += data;
    else
        native.sendInput(data);
};
term.io.onVTKeyStroke = (data) => {
    native.sendInput(data);
};

// hterm size updates native size
term.io.onTerminalResize = () => native.resize();
exports.getSize = () => [term.screenSize.width, term.screenSize.height];

// selection, copying
term.scrollPort_.screen_.contentEditable = false;
term.blur();
term.focus();
exports.copy = () => term.copySelectionToClipboard();

// focus
// This listener blocks blur events that come in because the webview has lost first responder
term.scrollPort_.screen_.addEventListener('blur', (e) => {
    if (e.target.ownerDocument.activeElement == e.target) {
        e.stopPropagation();
    }
}, {capture: true});
// On the whole document, because hterm puts an invisible element outside of the screen where a program got a click, and the
// next tap there would hide the keyboard
term.document_.addEventListener('mousedown', (e) => {
    // Taps while there is a selection should be left to the selection view
    if ((document.getSelection().rangeCount != 0) &&
        (!document.getSelection().isCollapsed)) return;
    native.focus();
});
exports.setFocused = (focus) => {
    if (focus)
        term.focus();
    else
        term.blur();
};
term.scrollPort_.screen_.addEventListener('focus', (e) => native.syncFocus());

// scrolling
// Disable hterm builtin touch scrolling
term.scrollPort_.onTouch = (e) => {
    // Convince hterm that we called preventDefault() and that it shouldn't do more handling, but don't actually call it because that would break text selection
    Object.defineProperty(e, 'defaultPrevented', {value: true});
};
// Scroll to bottom wrapper
exports.scrollToBottom = () => term.scrollEnd();
// Set scroll position
exports.newScrollTop = (y, resized) => {
    // If the native scroll view moved because its size changed, that doesn't mean that the user wants to leave the end
    if (resized && (resizeTimer !== null ? resizedAtEnd : term.scrollPort_.isScrolledEnd)) {
        stayAtEnd();
        return;
    }
    // two lines instead of one because the value you read out of scrollTop can be different from the value you write into it
    term.scrollPort_.screen_.scrollTop = y;
    lastScrollTop = term.scrollPort_.screen_.scrollTop;
};

// Rotating the device and moving the keyboard change the size a few times in a row, and scroll positions from in between can
// arrive late. If the end was visible before all of that, make sure that it still is afterwards.
let resizeTimer = null;
let resizedAtEnd = false;
function stayAtEnd() {
    if (resizeTimer === null)
        resizedAtEnd = term.scrollPort_.isScrolledEnd;
    else
        clearTimeout(resizeTimer);
    resizeTimer = setTimeout(() => {
        resizeTimer = null;
        if (resizedAtEnd)
            term.scrollEnd();
    }, 300);
}
// The user started scrolling, so leave it alone
exports.userScrolled = () => resizedAtEnd = false;
const realResize = hterm.ScrollPort.prototype.resize;
hterm.ScrollPort.prototype.resize = function() {
    stayAtEnd();
    realResize.call(this);
};

// Send scroll height and position to native code
let lastScrollHeight, lastScrollTop;
function syncScroll() {
    const scrollHeight = parseFloat(term.scrollPort_.scrollArea_.style.height);
    if (scrollHeight != lastScrollHeight)
        native.newScrollHeight(scrollHeight);
    lastScrollHeight = scrollHeight;

    const scrollTop = term.scrollPort_.screen_.scrollTop;
    if (scrollTop != lastScrollTop)
        native.newScrollTop(scrollTop);
    lastScrollTop = scrollTop;
}

const realSyncScrollHeight = hterm.ScrollPort.prototype.syncScrollHeight;
hterm.ScrollPort.prototype.syncScrollHeight = function() {
    realSyncScrollHeight.call(this);
    syncScroll();
};
term.scrollPort_.screen_.addEventListener('scroll', syncScroll);

// Full-screen programs (less, vim, tmux, ...) use the alternate screen, which has no scrollback. hterm adds the lines that
// scroll off it to the normal scrollback, so give it its own, and bring the normal one back afterwards.
let primaryScrollback = null;
const realSetAlternateMode = hterm.Terminal.prototype.setAlternateMode;
hterm.Terminal.prototype.setAlternateMode = function(state) {
    if (state != this.isPrimaryScreen())
        return;
    if (state) {
        primaryScrollback = this.scrollbackRows_;
        this.scrollbackRows_ = [];
    } else {
        this.scrollbackRows_ = primaryScrollback;
        primaryScrollback = null;
    }
    this.scrollPort_.resetCache();
    realSetAlternateMode.call(this, state);
    this.scrollEnd();
};
const realClearScrollback = hterm.Terminal.prototype.clearScrollback;
hterm.Terminal.prototype.clearScrollback = function() {
    if (primaryScrollback !== null)
        primaryScrollback.length = 0;
    realClearScrollback.call(this);
};

// hterm does this when a program gets a mouse click. It fails when nothing was ever selected, which is normal on iOS, and
// then the program only gets the end of the click.
const {prototype: selectionPrototype} = term.document_.defaultView.Selection;
const realCollapseToEnd = selectionPrototype.collapseToEnd;
selectionPrototype.collapseToEnd = function() {
    if (this.rangeCount != 0)
        realCollapseToEnd.call(this);
};

// When a program asked for mouse events or uses the alternate screen, scrolling is up to the program. Native code then
// calls scrollProgram instead of newScrollTop.
const reportsWheel = () => term.vt.mouseReport != term.vt.MOUSE_REPORT_DISABLED && term.vt.mouseReport != term.vt.MOUSE_REPORT_PRESS;
let lastScrollMode = null;
function syncScrollMode() {
    const mode = reportsWheel() || !term.isPrimaryScreen();
    if (mode === lastScrollMode || !webkit.messageHandlers.programScrolls)
        return;
    lastScrollMode = mode;
    unsentScroll = waitingLines = 0;
    native.programScrolls(mode);
}
exports.resendScrollMode = () => {
    lastScrollMode = null;
    syncScrollMode();
};
// Scroll up by this many pixels (or down, if it's negative), at this position. Programs get mouse wheel events if they
// asked for them, and arrow keys otherwise, like in other terminals.
//
// A swipe asks for more lines than some programs can draw one by one. So some are sent, and more when the program has
// drawn something, or after a moment if it doesn't. The rest wait, but not many of them, so scrolling ends soon after the
// swipe does. Some programs scroll further when many wheel events arrive at once, so at most 3 are sent together.
const MAX_WAITING_LINES = 20;
let unsentScroll = 0;
let waitingLines = 0;
let scrollPosition = null;
let scrollTimer = null;
exports.scrollProgram = (distance, x, y) => {
    unsentScroll += distance;
    const height = term.scrollPort_.characterSize.height;
    const lines = Math.trunc(unsentScroll / height);
    if (lines == 0)
        return;
    unsentScroll -= lines * height;
    if (lines > 0 != waitingLines > 0)
        waitingLines = 0;
    waitingLines = lib.f.clamp(waitingLines + lines, -MAX_WAITING_LINES, MAX_WAITING_LINES);
    scrollPosition = {x, y};
    if (scrollTimer === null)
        sendScroll();
};
function sendScroll() {
    clearTimeout(scrollTimer);
    scrollTimer = null;
    if (waitingLines == 0)
        return;
    const up = waitingLines > 0;
    const wheel = reportsWheel();
    const count = wheel ? Math.min(Math.ceil(Math.abs(waitingLines) / 3), 3) : Math.abs(waitingLines);
    waitingLines -= up ? count : -count;
    scrollTimer = setTimeout(sendScroll, 100);
    if (!wheel) {
        const start = term.keyboard.applicationCursor ? '\x1bO' : '\x1b[';
        native.sendInput((start + (up ? 'A' : 'B')).repeat(count));
        return;
    }
    const {width, height} = term.scrollPort_.characterSize;
    const padding = term.scrollPort_.screenPaddingSize;
    const cell = (position, size, max) => lib.f.clamp(Math.floor((position - padding) / size) + 1, 1, max);
    collectedInput = '';
    term.vt.onTerminalMouse_({
        type: 'wheel',
        deltaY: up ? -1 : 1,
        terminalRow: cell(scrollPosition.y - term.scrollPort_.visibleRowTopMargin, height, term.screenSize.height),
        terminalColumn: cell(scrollPosition.x, width, term.screenSize.width),
        preventDefault: () => {},
    });
    const input = collectedInput;
    collectedInput = null;
    if (input != '')
        native.sendInput(input.repeat(count));
}

exports.updateStyle = ({foregroundColor, backgroundColor, fontFamily, fontSize, colorPaletteOverrides, blinkCursor, cursorShape}) => {
    term.getPrefs().set('background-color', backgroundColor);
    term.getPrefs().set('foreground-color', foregroundColor);
    term.getPrefs().set('cursor-color', foregroundColor);
    term.getPrefs().set('font-family', fontFamily);
    term.getPrefs().set('font-size', fontSize);
    term.getPrefs().set('color-palette-overrides', colorPaletteOverrides);
    term.getPrefs().set('cursor-blink', blinkCursor);
    term.getPrefs().set('cursor-shape', cursorShape);
};

exports.getCharacterSize = () => {
    return [term.scrollPort_.characterSize.width, term.scrollPort_.characterSize.height];
};

exports.clearScrollback = () => term.clearScrollback();
exports.setUserGesture = () => term.accessibilityReader_.hasUserGesture = true;

hterm.openUrl = (url) => native.openLink(url);

native.load();
syncScrollMode();
native.syncFocus();

}
