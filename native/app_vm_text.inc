/* Storage for normal Z# Window textInput elements. Keep UTF-8 bytes and the
 * file's line endings intact. Caret positions never split UTF-8 or CRLF. */
static Text input_get_text(const Element *e) {
    return (Text){e->edit.data ? e->edit.data : (const uint8_t *)"", e->edit.n};
}
static size_t input_bytes(const Element *e) {
    return e->edit.data ? zos_desktop_allocation_bytes(e->edit.data) : 0;
}
static bool input_reserve(Element *e, unsigned n) {
    if (n <= e->edit.capacity) return true;
    if (n > DOCUMENT_LIMIT) return false;
    unsigned capacity = e->edit.capacity ? e->edit.capacity : 256;
    while (capacity < n) capacity *= 2;
    if (vm.input_bytes - e->edit.capacity + capacity > 2u * DOCUMENT_LIMIT) return false;
    uint8_t *data = zos_desktop_alloc(capacity);
    if (!data) return false;
    if (e->edit.data) {
        memcpy(data, e->edit.data, e->edit.n);
        zos_desktop_free(e->edit.data);
    }
    vm.input_bytes += capacity - e->edit.capacity;
    e->edit.data = data;
    e->edit.capacity = capacity;
    return true;
}
static unsigned input_next(Text text, unsigned at) {
    if (at >= text.n) return text.n;
    if (text.p[at++] == '\r' && at < text.n && text.p[at] == '\n') return at + 1;
    while (at < text.n && (text.p[at] & 0xc0) == 0x80) ++at;
    return at;
}
static unsigned input_prev(Text text, unsigned at) {
    if (!at) return 0;
    if (text.p[--at] == '\n' && at && text.p[at-1] == '\r') return at - 1;
    while (at && (text.p[at] & 0xc0) == 0x80) --at;
    return at;
}
static bool line_break(uint8_t c) { return c == '\r' || c == '\n'; }
/* Keep a cursor in logical lines. Adjacent keystrokes do not rescan the
 * entire file, and UTF-8 code points / CRLF each count once, as in Z#. */
static void input_metrics_to(Element *e, unsigned target) {
    Text t=input_get_text(e);
    while (e->edit.metric_at > target) {
        unsigned at=input_prev(t,e->edit.metric_at);
        if (line_break(t.p[at])) {
            --e->edit.line;
            e->edit.column=1;
            for (unsigned p=at; p && !line_break(t.p[p-1]); p=input_prev(t,p))
                ++e->edit.column;
        } else --e->edit.column;
        e->edit.metric_at=at;
    }
    while (e->edit.metric_at < target) {
        if (line_break(t.p[e->edit.metric_at])) {
            ++e->edit.line;
            e->edit.column=1;
        } else ++e->edit.column;
        e->edit.metric_at=input_next(t,e->edit.metric_at);
    }
}
static bool input_set_text(Element *e, Text text) {
    if (text.n > DOCUMENT_LIMIT) return false;
    unsigned count = 0, lines=1;
    bool crlf = false;
    for (unsigned at = 0; at < text.n; at = input_next(text, at)) {
        if (++count > e->edit.max_chars) return false;
        if (line_break(text.p[at])) ++lines;
        if (text.p[at] == '\r' && at+1 < text.n && text.p[at+1] == '\n') crlf = true;
    }
    if (!input_reserve(e, text.n)) return false;
    if (text.n) memmove(e->edit.data, text.p, text.n);
    e->edit.n = text.n;
    e->edit.characters = count;
    e->edit.crlf = crlf;
    e->edit.caret = e->edit.anchor = e->edit.top = e->edit.left = 0;
    e->edit.lines=lines;
    e->edit.metric_at=0;
    e->edit.line=e->edit.column=1;
    e->edit.changed = false;
    if (e->track_metrics) vm.metrics_pending=vm.check_baseline=true;
    vm.confirm_close = false;
    return true;
}
static void input_focus(Element *e, bool focused) {
    if (focused) vm.selected = (unsigned)(e - vm.ui);
    else if (vm.selected == (unsigned)(e - vm.ui)) vm.selected = vm.nels;
    vm.dirty = true;
}
static void input_saved(Text saved) {
    for (unsigned i = 0; i < vm.nels; ++i) {
        Element *e = &vm.ui[i];
        if (e->edit.changed && e->edit.multiline && equal(input_get_text(e), saved))
            e->edit.changed = false;
    }
    vm.confirm_close = false;
}
static void input_release(void) {
    for (unsigned i = 0; i < vm.nels; ++i)
        if (vm.ui[i].edit.data) zos_desktop_free(vm.ui[i].edit.data);
}
