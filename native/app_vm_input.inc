static void rectangle(uint32_t ox, uint32_t oy, struct rect r, uint32_t col);
static Text document_setting(const char *key);
struct input_grid { unsigned font, line, width, rows, px, py; };
static struct input_grid input_grid(struct rect r, Element *e) {
    unsigned font = e->style.font_px;
    if (font < 12) font = 12;
    if (font > 32) font = 32;
    unsigned line = font + 3;
    unsigned px=e->style.padding ? e->style.padding : 6;
    unsigned py=e->style.padding ? e->style.padding : 4;
    if (!e->edit.multiline && r.h>(int)font) py=((unsigned)r.h-font)/2;
    return (struct input_grid){font,line,r.w>(int)(2*px) ? (unsigned)r.w-2*px : 1,
                 e->edit.multiline && r.h>=(int)(line+2*py) ? ((unsigned)r.h-2*py)/line : 1,px,py};
}
static unsigned advance_glyph(Element *e, uint8_t c, unsigned x) {
    unsigned font=e->style.font_px;
    if (font<12) font=12;
    if (font>32) font=32;
    if (c=='\t') {
        unsigned tab=4*zos_ui_glyph_width(' ',font);
        return tab ? tab-x%tab : 1;
    }
    unsigned advance=zos_ui_glyph_width(c<128 ? c : '?',font);
    return advance ? advance : 1;
}
struct input_row { unsigned end, next; };
static struct input_row row_bounds(Element *e, unsigned start, unsigned cols) {
    Text text = input_get_text(e);
    unsigned at = start, col = 0;
    while (at < text.n && !line_break(text.p[at])) {
        unsigned advance = advance_glyph(e, text.p[at], col);
        if (e->edit.multiline && e->edit.wrap && col && col+advance > cols)
            return (struct input_row){at, at};
        col += advance;
        at = input_next(text, at);
    }
    return (struct input_row){at, at < text.n ? input_next(text, at) : text.n+1};
}
static unsigned row_at(Element *e, unsigned start, unsigned caret, unsigned cols) {
    struct input_row r;
    while ((r = row_bounds(e, start, cols)).next <= caret) start = r.next;
    return start;
}
static unsigned row_column(Element *e, Text text, unsigned start, unsigned caret) {
    unsigned col = 0;
    while (start < caret) {
        col += advance_glyph(e, text.p[start], col);
        start = input_next(text, start);
    }
    return col;
}
static unsigned at_column(Element *e, Text text, unsigned at, unsigned end, unsigned target) {
    unsigned col = 0;
    while (at < end) {
        unsigned advance = advance_glyph(e, text.p[at], col);
        if (col + (advance+1)/2 > target) break;
        col += advance;
        at = input_next(text, at);
    }
    return at;
}
static unsigned previous_row(Element *e, unsigned start, unsigned cols) {
    if (!start) return 0;
    Text text = input_get_text(e);
    unsigned last = input_prev(text, start), at = last;
    while (at && !line_break(text.p[at-1])) --at;
    return row_at(e, at, last, cols);
}
static void scroll_to_caret(Element *e, struct input_grid g) {
    unsigned at = e->edit.top, row = 0;
    if (at > e->edit.caret) {
        at = e->edit.caret;
        while (at && !line_break(e->edit.data[at-1])) --at;
        e->edit.top = at = row_at(e, at, e->edit.caret, g.width);
    }
    struct input_row bounds;
    while ((bounds = row_bounds(e, at, g.width)).next <= e->edit.caret) {
        at = bounds.next;
        if (++row >= g.rows) e->edit.top = row_bounds(e, e->edit.top, g.width).next;
    }
    if (!e->edit.multiline || !e->edit.wrap) {
        unsigned col = row_column(e,input_get_text(e), at, e->edit.caret);
        if (col < e->edit.left) e->edit.left = col;
        if (col >= e->edit.left + g.width) e->edit.left = col + 1 - g.width;
    } else e->edit.left = 0;
}
static unsigned row_inset(Element *e, Text t, unsigned start, unsigned end, unsigned width) {
    if (e->style.align<0) return 0;
    unsigned line_width=row_column(e,t,start,end);
    if (line_width>=width) return 0;
    return e->style.align>0 ? width-line_width : (width-line_width)/2;
}
static void input_click(Element *e, unsigned x, unsigned y, bool extend) {
    struct rect r = box(e);
    struct input_grid g = input_grid(r, e);
    unsigned target = (int)y > r.y+(int)g.py ? (unsigned)((int)y-r.y-(int)g.py) / g.line : 0;
    if (target>g.rows) target=g.rows;
    unsigned col = (int)x > r.x+(int)g.px ? (unsigned)((int)x-r.x-(int)g.px) : 0;
    unsigned at = e->edit.top;
    struct input_row row = row_bounds(e, at, g.width);
    while (target-- && row.next <= e->edit.n) {
        at = row.next;
        row = row_bounds(e, at, g.width);
    }
    Text t=input_get_text(e);
    unsigned inset=row_inset(e,t,at,row.end,g.width);
    unsigned caret=at_column(e,t,at,row.end,(col>inset ? col-inset : 0)+e->edit.left);
    if (caret!=e->edit.caret) {
        e->edit.caret=caret;
        if (e->track_metrics) vm.metrics_pending=true;
        vm.dirty=true;
    }
    if (!extend) e->edit.anchor=caret;
    vm.confirm_close=false;
}
static bool input_change(Element *e, unsigned from, unsigned to, const uint8_t *data, unsigned n) {
    unsigned characters = e->edit.characters, lines=e->edit.lines;
    unsigned caret=e->edit.caret, anchor=e->edit.anchor;
    if (caret!=anchor) {
        from=caret<anchor ? caret : anchor;
        to=caret<anchor ? anchor : caret;
    }
    Text t=input_get_text(e);
    for (unsigned at=from;at<to;at=input_next(t,at)) {
        --characters;
        if (line_break(t.p[at])) --lines;
    }
    if (n) ++characters; /* one typed character, or one CRLF */
    if (n && line_break(data[0])) ++lines;
    /* Deleting between a bare CR and LF, or typing LF after CR, creates one
     * logical newline. The cached caret must stay on a code-point boundary. */
    bool joins_crlf=from && t.p[from-1]=='\r' &&
                    (n ? data[0]=='\n' : to<t.n && t.p[to]=='\n');
    if (joins_crlf) { --characters; --lines; }
    unsigned total = e->edit.n - (to-from) + n;
    if (characters > e->edit.max_chars || !input_reserve(e,total)) {
        vm.io_error = "Text field is full.";
        return false;
    }
    unsigned last_valid=joins_crlf ? from-1 : from;
    if (e->edit.metric_at>last_valid) input_metrics_to(e,last_valid);
    if (e->edit.n > to) memmove(e->edit.data+from+n, e->edit.data+to, e->edit.n-to);
    if (n) memcpy(e->edit.data+from,data,n);
    e->edit.n = total; e->edit.characters = characters; e->edit.caret = from+n;
    if (joins_crlf && !n) ++e->edit.caret;
    e->edit.anchor=e->edit.caret;
    e->edit.lines=lines;
    if (e->track_metrics) vm.metrics_pending=true;
    if (last_valid < e->edit.top) e->edit.top = 0;
    e->edit.changed = true;
    return true;
}
bool zos_app_vm_wants_keys(void) { return vm.active && vm.has_inputs; }
bool zos_app_vm_handles_escape(void) {
    if (!zos_app_vm_wants_keys()) return false;
    if (vm.confirm_close || open_menu()) return true;
    Text path=document_setting("filename"), win, field;
    if (!split(&path,'.',&win) || !equal(win,vm.window) || !split(&path,'.',&field)) return false;
    for (unsigned i=0;i<vm.nels;++i)
        if (visible(&vm.ui[i]) && vm.ui[i].kind==TEXT_INPUT && equal(vm.ui[i].name,field))
            return true;
    return false;
}
bool zos_app_vm_can_close(void) {
    if (!vm.active || vm.confirm_close) return true;
    for (unsigned i=0; i<vm.nels; ++i) {
        if (vm.ui[i].track_metrics) compare_saved(&vm.ui[i]);
        if (vm.ui[i].edit.multiline && vm.ui[i].edit.changed) {
            vm.confirm_close = vm.dirty = true;
            return false;
        }
    }
    return true;
}
static int handle_key(uint32_t key) {
    if (!zos_app_vm_wants_keys() || vm.fn >= 0) return 0;
    if (key==27 && zos_app_vm_handles_escape()) {
        if (!vm.confirm_close) callback(open_menu() ? vm.dismiss : document_setting("escape"));
        vm.confirm_close=false; vm.io_error=NULL; vm.dirty=true;
        return 1;
    }
    vm.confirm_close = false;
    vm.io_error = NULL;
    if (key >= 0x2000+'a' && key <= 0x2000+'z') {
        char name[] = "ctrl-shift-a";
        name[11] = (char)(key-0x2000);
        Text action = document_setting(name);
        if (action.n) { callback(action); vm.dirty = true; return 1; }
        key -= 0x1000;
    }
    if (key >= 0x1000+'a' && key <= 0x1000+'z') {
        char name[] = "ctrl-a";
        name[5] = (char)(key-0x1000);
        Text action = document_setting(name);
        if (action.n) { callback(action); vm.dirty = true; return 1; }
    }
    Element *menu=open_menu();
    if (key == 9 || key == 263 || (menu && (key==256 || key==257))) {
        bool back=key==263 || key==256;
        for (unsigned i = 0; i < vm.nels; ++i) {
            vm.selected = (vm.selected + (back ? vm.nels-1 : 1)) % vm.nels;
            Element *next = &vm.ui[vm.selected];
            if (menu && next->parent!=(unsigned)(menu-vm.ui)+1) continue;
            if (visible(next) && (next->kind == TEXT_INPUT || next->kind == BUTTON)) break;
        }
    } else if (vm.selected < vm.nels) {
        Element *e = &vm.ui[vm.selected];
        if (!visible(e)) return 0;
        if (e->kind == BUTTON) {
            if (key == 13 || key == ' ') callback(e->callback);
        } else if (e->kind == TEXT_INPUT) {
            Text t = input_get_text(e);
            unsigned at = e->edit.caret;
            struct input_grid g = input_grid(box(e), e);
            bool extend=key>=0x4000+256 && key<=0x4000+262;
            if (extend) key-=0x4000;
            if (key == 0x1000+'a') { e->edit.anchor=0; e->edit.caret=t.n; }
            else if (key == 258 || key == 259) {
                if (!extend && at!=e->edit.anchor)
                    e->edit.caret=((key==258)==(at<e->edit.anchor)) ? at : e->edit.anchor;
                else e->edit.caret = key == 258 ? input_prev(t,at) : input_next(t,at);
                if (!extend) e->edit.anchor=e->edit.caret;
            } else if (key == 256 || key == 257 || key == 261 || key == 262) {
                unsigned first = row_at(e, e->edit.top <= at ? e->edit.top : 0, at, g.width);
                struct input_row row = row_bounds(e,first,g.width);
                unsigned col = row_column(e,t,first,at);
                if (key == 261) e->edit.caret = first;
                else if (key == 262) e->edit.caret = row.end == row.next ? input_prev(t,row.end) : row.end;
                else if ((key == 256 && first) || (key == 257 && row.next <= t.n)) {
                    unsigned next = key == 256 ? previous_row(e,first,g.width) : row.next;
                    e->edit.caret = at_column(e,t,next,row_bounds(e,next,g.width).end,col);
                }
                if (!extend) e->edit.anchor=e->edit.caret;
            } else if (key == 8 || key == 260) {
                if (e->edit.anchor!=at || (key == 8 ? at != 0 : at < t.n))
                    input_change(e,key == 8 ? input_prev(t,at) : at,key == 8 ? at : input_next(t,at),NULL,0);
            } else if (key >= 32 && key <= 126) {
                uint8_t c = (uint8_t)key;
                input_change(e,at,at,&c,1);
            } else if (key == 13 && e->callback.n) {
                callback(e->callback);
            } else if (key == 13 && e->edit.multiline) {
                const uint8_t *newline = (const uint8_t *)(e->edit.crlf ? "\r\n" : "\n");
                input_change(e,at,at,newline,e->edit.crlf ? 2 : 1);
            } else if (key == 27) e->edit.anchor=at;
            if (at!=e->edit.caret && e->track_metrics) vm.metrics_pending=true;
            scroll_to_caret(e,g);
        }
    }
    vm.dirty = true;
    return 1;
}
bool zos_app_vm_key_busy(void) { return vm.fn >= 0; }
int zos_app_vm_key(uint32_t key) {
    if (!handle_key(key)) return 0;
    // Apply a focus change made by this callback before consuming the next
    // queued key. A waiting or long-running callback resumes on normal ticks.
    if (vm.error || (vm.fn >= 0 && !run_slice()) || !finish_events()) {
        vm.active = false;
        return -1;
    }
    return 1;
}
static void draw_input(unsigned ox, unsigned oy, struct rect r, Element *e) {
    Text t = input_get_text(e);
    struct input_grid g = input_grid(r,e);
    bool focus = vm.selected == (unsigned)(e-vm.ui);
    if (focus) scroll_to_caret(e,g);
    unsigned start = e->edit.top;
    int right = r.x+r.w-(int)g.px+1;
    if (right > (int)vm.width) right = (int)vm.width;
    for (unsigned y=0; y<g.rows && start<=t.n; ++y) {
        int py = r.y+(int)g.py + (int)(y*g.line);
        struct input_row row = row_bounds(e,start,g.width);
        unsigned inset=row_inset(e,t,start,row.end,g.width);
        if (py >= 0 && py+(int)g.font <= (int)vm.height && py+(int)g.font<=r.y+r.h) {
            unsigned col=0;
            for (unsigned p=start; p<=row.end; p=input_next(t,p)) {
                int px = r.x+(int)g.px+(int)inset+(int)col-(int)e->edit.left;
                if (px >= right) break;
                if (col>=e->edit.left && px>=0) {
                    bool selected=(p>=e->edit.anchor && p<e->edit.caret) ||
                                  (p>=e->edit.caret && p<e->edit.anchor);
                    if (focus && p==e->edit.caret && e->edit.anchor==e->edit.caret)
                        rectangle(ox,oy,(struct rect){px-1,py,1,(int)g.font},e->style.caret);
                    if (focus && selected) {
                        int advance=p<row.end ? (int)advance_glyph(e,t.p[p],col) : 3;
                        if (advance>right-px) advance=right-px;
                        rectangle(ox,oy,(struct rect){px,py,advance,(int)g.font},e->style.selection_bg);
                    }
                    if (p<row.end) {
                        if (t.p[p]!='\t') zos_ui_glyph(t.p[p]<128 ? t.p[p] : '?',
                            ox+(unsigned)px,oy+(unsigned)py,focus && selected ? e->style.selection_fg : e->style.fg,g.font,ox+(unsigned)right);
                    }
                }
                if (p==row.end) break;
                col+=advance_glyph(e,t.p[p],col);
            }
        }
        start = row.next;
    }
    int left=r.x+(int)g.px, top=r.y+(int)g.py;
    if (!t.n && !focus && e->label[0] && left>=0 && top>=0 &&
        top+(int)g.font<=(int)vm.height && top+(int)g.font<=r.y+r.h && left<right) {
        unsigned pen=(unsigned)left;
        for (unsigned i=0; e->label[i] && pen<(unsigned)right; ++i)
            pen += zos_ui_glyph((uint8_t)e->label[i],ox+pen,oy+(unsigned)top,e->style.fg,g.font,ox+(unsigned)right);
    }
    if (focus && !e->edit.multiline) rectangle(ox,oy,(struct rect){r.x+2,r.y+r.h-2,r.w-4,1},e->style.caret);
}
