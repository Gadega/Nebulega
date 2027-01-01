/* The constants tools/fp_fold.py moved off the RSX: instructions of a pixel program whose inputs were constants only,
   computed here when the program's constants are patched (once per cached variant), their results the constants k<j>.
   The program travels in the first one's name: "k0!" then ops split by '/':
     Q(x~y~z~w)                       the next literal vector (q0, q1, ...)
     On[s](<a>.<mask>=src&src...)     O the op's letter (kOps: M MOV, A ADD, U MUL, D MAD, ... = SEQ, < SLT ...), n the
                                      precision (r h x: x clamps to the fixed range), s saturates; register t<a> written
     K<j>=t<a>                        k<j> takes register t<a> as it is now
   a source: [-][a]ref[.swizzle] (1-4 letters, the last repeated; none is xyzw), ref q<i> (a literal), t<a>, m<r> (pixel
   row r), n<r> (mr: 1 / m[r]), f<r> (mf: m[r]'s fog range), l<r> (light row r). Needs slim_values (render_rsx.c). */
#ifndef SMG_FP_FOLD_H
#define SMG_FP_FOLD_H
enum { FOLD_TEMPS = 48, FOLD_KS = 32, FOLD_LITS = 32 };
static uint32_t gFoldEvals, gFoldErrors;
static int fold_comp(char c) { return c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : c == 'w' ? 3 : -1; }
/* One source at *pp: its swizzled value into v; 0 on a fault. */
static int fold_src(const char** pp, const RDraw* d, float (*t)[4], float (*lit)[4], int nlit, float v[4]) {
    const char* p = *pp;
    int neg = 0, ab = 0;
    if (*p == '-') neg = 1, p++;
    if (*p == 'a') ab = 1, p++;
    float base[4] = {0, 0, 0, 0};
    const char kind = *p++;
    if (kind == '#') {
        for (int c = 0; c < 4; c++) {
            char* end;
            base[c] = strtof(p, &end);
            if (end == p) return 0;
            p = end;
            if (c < 3) { if (*p != '~') return 0; p++; }
        }
    } else {
        char* end;
        const long r = strtol(p, &end, 10);
        if (end == p || r < 0) return 0;
        p = end;
        if (kind == 't') { if (r >= FOLD_TEMPS) return 0; memcpy(base, t[r], 16); }
        else if (kind == 'q') { if (r >= nlit) return 0; memcpy(base, lit[r], 16); }
        else if (kind == 'm') { if ((uint32_t)r < d->pixel_row_count) memcpy(base, d->pixel_rows[r], 16); }
        else if (kind == 'n' || kind == 'f') { if ((uint32_t)r < d->pixel_row_count) slim_values(kind == 'f', d->pixel_rows[r], base); }
        else if (kind == 'l') { if ((uint32_t)r < d->light_row_count) memcpy(base, d->light_rows[r], 16); }
        else return 0;
    }
    int sw[4] = {0, 1, 2, 3};
    if (*p == '.') {
        p++;
        int n = 0;
        while (n < 4 && fold_comp(*p) >= 0) sw[n++] = fold_comp(*p++);
        if (!n) return 0;
        for (int c = n; c < 4; c++) sw[c] = sw[n - 1];
    }
    for (int c = 0; c < 4; c++) {
        float x = base[sw[c]];
        if (ab) x = fabsf(x);
        v[c] = neg ? -x : x;
    }
    *pp = p;
    return 1;
}
/* Runs the program in `prog` (after "k0!") for draw d: k[j] filled for each CAP. 1, or 0 on a fault (k left zero). */
static int fold_eval(const char* prog, const RDraw* d, float (*k)[4]) {
    float t[FOLD_TEMPS][4], lit[FOLD_LITS][4];
    int nlit = 0;
    memset(t, 0, sizeof(t));
    memset(k, 0, sizeof(float[4]) * FOLD_KS);
    gFoldEvals++;
    const char* p = prog;
    while (*p) {
        if (p[0] == 'K') {
            char* end;
            const long j = strtol(p + 1, &end, 10);
            if (end == p + 1 || j < 0 || j >= FOLD_KS || end[0] != '=' || end[1] != 't') goto bad;
            p = end + 2;
            const long r = strtol(p, &end, 10);
            if (end == p || r < 0 || r >= FOLD_TEMPS) goto bad;
            memcpy(k[j], t[r], 16);
            p = end;
        } else if (p[0] == 'Q' && p[1] == '(') {
            if (nlit == FOLD_LITS) goto bad;
            p += 2;
            for (int c = 0; c < 4; c++) {
                char* end;
                lit[nlit][c] = strtof(p, &end);
                if (end == p) goto bad;
                p = end;
                if (*p++ != (c < 3 ? '~' : ')')) goto bad;
            }
            nlit++;
        } else {
            static const char kOps[] = "MMOVAADDUMULDMADNMINXMAXFFLRCFRCPRCPRRSQEEX2LLG23DP34DP42DP2ZNRM=SEQ!SNE<SLT{SLE>SGT}SGE";
            const char* found = NULL;
            for (const char* o = kOps; *o; o += 4)
                if (*o == p[0]) { found = o + 1; break; }
            if (!found) goto bad;
            const char op[4] = {found[0], found[1], found[2], 0};
            p++;
            const char prec = *p == 'x' ? 'X' : *p == 'h' ? 'H' : *p == 'r' ? 'R' : 0;
            if (!prec) goto bad;
            p++;
            int sat = 0;
            if (*p == 's') sat = 1, p++;
            if (*p++ != '(') goto bad;
            char* end;
            const long r = strtol(p, &end, 10);
            if (end == p || r < 0 || r >= FOLD_TEMPS || *end != '.') goto bad;
            p = end + 1;
            int mask[4] = {0, 0, 0, 0};
            while (*p != '=') {
                const int c = fold_comp(*p++);
                if (c < 0) goto bad;
                mask[c] = 1;
            }
            p++;
            float s[3][4];
            int n = 0;
            for (;;) {
                if (n == 3 || !fold_src(&p, d, t, lit, nlit, s[n])) goto bad;
                n++;
                if (*p == '&') { p++; continue; }
                if (*p == ')') { p++; break; }
                goto bad;
            }
            float res[4] = {0, 0, 0, 0};
            const float* a = s[0];
            const float* b = s[1];
            if (!strcmp(op, "MOV")) memcpy(res, a, 16);
            else if (!strcmp(op, "ADD") && n == 2) for (int c = 0; c < 4; c++) res[c] = a[c] + b[c];
            else if (!strcmp(op, "MUL") && n == 2) for (int c = 0; c < 4; c++) res[c] = a[c] * b[c];
            else if (!strcmp(op, "MAD") && n == 3) for (int c = 0; c < 4; c++) res[c] = a[c] * b[c] + s[2][c];
            else if (!strcmp(op, "MIN") && n == 2) for (int c = 0; c < 4; c++) res[c] = fminf(a[c], b[c]);
            else if (!strcmp(op, "MAX") && n == 2) for (int c = 0; c < 4; c++) res[c] = fmaxf(a[c], b[c]);
            else if (!strcmp(op, "FLR")) for (int c = 0; c < 4; c++) res[c] = floorf(a[c]);
            else if (!strcmp(op, "FRC")) for (int c = 0; c < 4; c++) res[c] = a[c] - floorf(a[c]);
            else if (!strcmp(op, "RCP")) { const float x = 1.0f / a[0]; for (int c = 0; c < 4; c++) res[c] = x; }
            else if (!strcmp(op, "RSQ")) { const float x = 1.0f / sqrtf(fabsf(a[0])); for (int c = 0; c < 4; c++) res[c] = x; }
            else if (!strcmp(op, "EX2")) { const float x = exp2f(a[0]); for (int c = 0; c < 4; c++) res[c] = x; }
            else if (!strcmp(op, "LG2")) { const float x = log2f(fabsf(a[0])); for (int c = 0; c < 4; c++) res[c] = x; }
            else if (!strcmp(op, "DP3") && n == 2) { const float x = a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; for (int c = 0; c < 4; c++) res[c] = x; }
            else if (!strcmp(op, "DP4") && n == 2) { const float x = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]; for (int c = 0; c < 4; c++) res[c] = x; }
            else if (!strcmp(op, "DP2") && n == 2) { const float x = a[0] * b[0] + a[1] * b[1]; for (int c = 0; c < 4; c++) res[c] = x; }
            else if (!strcmp(op, "NRM")) {
                const float l = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
                for (int c = 0; c < 3; c++) res[c] = a[c] / l;
            }
            else if (op[0] == 'S' && n == 2) {
                for (int c = 0; c < 4; c++) {
                    const float x = a[c], y = b[c];
                    const int r2 = !strcmp(op, "SEQ") ? x == y : !strcmp(op, "SNE") ? x != y : !strcmp(op, "SLT") ? x < y :
                                   !strcmp(op, "SLE") ? x <= y : !strcmp(op, "SGT") ? x > y : !strcmp(op, "SGE") ? x >= y : -1;
                    if (r2 < 0) goto bad;
                    res[c] = r2 ? 1.0f : 0.0f;
                }
            }
            else goto bad;
            for (int c = 0; c < 4; c++) {
                float x = res[c];
                if (prec == 'X') x = x != x ? x : fminf(fmaxf(x, -2.0f), 2047.0f / 1024.0f);
                if (sat) x = x != x ? 0.0f : fminf(fmaxf(x, 0.0f), 1.0f);
                if (mask[c]) t[r][c] = x;
            }
        }
        if (*p == '/') p++;
        else if (*p) goto bad;
    }
    return 1;
bad:
    gFoldErrors++;
    memset(k, 0, sizeof(float[4]) * FOLD_KS);
    return 0;
}
/* k<j>: j, and the program when the name carries it (else NULL); -1 for another name. */
static int fold_name(const char* name, const char** prog) {
    if (name[0] != 'k' || name[1] < '0' || name[1] > '9') return -1;
    char* end;
    const long j = strtol(name + 1, &end, 10);
    if (j < 0 || j >= FOLD_KS) return -1;
    if (prog) *prog = *end == '!' ? end + 1 : NULL;
    return (int)j;
}
#endif
