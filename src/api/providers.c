/* F033 user-owned provider gateways. A provider names where an agent sends its requests (OpenRouter,
 * Bedrock, Vertex, Foundry, Vercel, Anthropic or OpenAI with the person's own key, or any
 * compatible URL). Keys are never stored: a provider names the environment variable that holds
 * the key on this computer, read when the agent starts. No aer account, proxy or markup: the agent
 * talks to the endpoint directly, and every session shows which endpoint gets its data. */
#include "cmd_int.h"
#include <ctype.h>

typedef struct { const char *kind, *claude_url, *codex_url; bool cloud; } pkind;
static const pkind KINDS[] = {
    { "anthropic", "https://api.anthropic.com", NULL, false },
    { "openai", NULL, "https://api.openai.com/v1", false },
    { "openrouter", "https://openrouter.ai/api", "https://openrouter.ai/api/v1", false },
    { "vercel", "https://ai-gateway.vercel.sh", "https://ai-gateway.vercel.sh/v1", false },
    { "bedrock", NULL, NULL, true },
    { "vertex", NULL, NULL, true },
    { "foundry", NULL, NULL, true },
    { "custom", NULL, NULL, false },
    { NULL, NULL, NULL, false },
};
static const pkind *kind_of(const char *k) { for (int i = 0; k && KINDS[i].kind; i++) if (!strcmp(KINDS[i].kind, k)) return &KINDS[i]; return NULL; }
/* variables a provider controls; inherited copies are dropped so data cannot go somewhere else */
const char *const cmd_provider_vars[] = { "ANTHROPIC_BASE_URL", "ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN", "CLAUDE_CODE_USE_BEDROCK", "CLAUDE_CODE_USE_VERTEX",
    "CLAUDE_CODE_USE_FOUNDRY", "ANTHROPIC_FOUNDRY_RESOURCE", "ANTHROPIC_FOUNDRY_API_KEY", "ANTHROPIC_VERTEX_PROJECT_ID", "CLOUD_ML_REGION", "AWS_REGION", "AWS_PROFILE",
    "OPENAI_BASE_URL", "OPENAI_API_KEY", NULL };

static bool env_name_ok(const char *s) {
    if (!s || !*s || strlen(s) > 64 || !(isupper((unsigned char)*s) || *s == '_')) return false;
    for (; *s; s++) if (!(isupper((unsigned char)*s) || isdigit((unsigned char)*s) || *s == '_')) return false;
    return true;
}
static bool word_ok(const char *s) { if (!s || !*s || strlen(s) > 64) return false; for (; *s; s++) if (!(isalnum((unsigned char)*s) || *s == '-' || *s == '_' || *s == '.')) return false; return true; }
static void pkey(const char *id, char k[96]) { snprintf(k, 96, "provider:%s", id); }

/* the endpoint that receives the agent's data, for a provider and agent ("" when not applicable) */
static bool endpoint(const aj *p, const char *agent, char *out, size_t n) {
    const pkind *k = kind_of(aj_str(p, "kind", "")); if (!k) return false;
    const char *url = sarg(p, "base_url");
    if (!strcmp(agent, "codex")) { /* OpenAI-compatible endpoints only */
        if (k->cloud || !strcmp(k->kind, "anthropic")) return false;
        if (!url) url = k->codex_url;
    } else {
        if (!strcmp(k->kind, "openai")) return false;
        if (!strcmp(k->kind, "bedrock")) { snprintf(out, n, "https://bedrock-runtime.%s.amazonaws.com", aj_str(p, "region", "")); return true; }
        if (!strcmp(k->kind, "vertex")) { snprintf(out, n, "https://%s-aiplatform.googleapis.com (project %s)", aj_str(p, "region", ""), aj_str(p, "project_id", "")); return true; }
        if (!strcmp(k->kind, "foundry")) { snprintf(out, n, "https://%s.services.ai.azure.com", aj_str(p, "resource", "")); return true; }
        if (!url) url = k->claude_url;
    }
    if (!url) return false;
    snprintf(out, n, "%s", url); return true;
}

/* environment for an agent started through provider `id`: "NAME=value" strings; -1 with err */
int cmd_provider_env(aa_host *h, const char *agent, const char *id, aa_strv *env, char *ep, size_t epn, aa_buf *err) {
    char k[96]; pkey(id, k); const aj *p = obj_get(h, AC_COLL_SETTINGS, k);
    if (!p) { aa_buf_printf(err, "provider %s was removed; choose another for this session", id); return -1; }
    if (!endpoint(p, agent, ep, epn)) { aa_buf_printf(err, "provider %s (%s) does not serve %s", id, aj_str(p, "kind", ""), agent); return -1; }
    const char *kn = aj_str(p, "key_env", NULL), *key = kn ? getenv(kn) : NULL;
    if (kn && (!key || !*key)) { aa_buf_printf(err, "provider %s reads its key from %s, which is not set where aer runs", id, kn); return -1; }
    const char *kind = aj_str(p, "kind", ""); bool codex = !strcmp(agent, "codex");
    aa_buf b = {0};
#define PUT(...) do { b.n = 0; aa_buf_printf(&b, __VA_ARGS__); aa_strv_push(env, aa_buf_cstr(&b)); } while (0)
    if (codex) { PUT("OPENAI_BASE_URL=%s", ep); if (key) PUT("OPENAI_API_KEY=%s", key); }
    else if (!strcmp(kind, "bedrock")) { PUT("CLAUDE_CODE_USE_BEDROCK=1"); PUT("AWS_REGION=%s", aj_str(p, "region", "")); if (sarg(p, "profile")) PUT("AWS_PROFILE=%s", aj_str(p, "profile", "")); }
    else if (!strcmp(kind, "vertex")) { PUT("CLAUDE_CODE_USE_VERTEX=1"); PUT("CLOUD_ML_REGION=%s", aj_str(p, "region", "")); PUT("ANTHROPIC_VERTEX_PROJECT_ID=%s", aj_str(p, "project_id", "")); }
    else if (!strcmp(kind, "foundry")) { PUT("CLAUDE_CODE_USE_FOUNDRY=1"); PUT("ANTHROPIC_FOUNDRY_RESOURCE=%s", aj_str(p, "resource", "")); if (key) PUT("ANTHROPIC_FOUNDRY_API_KEY=%s", key); }
    else if (!strcmp(kind, "anthropic") && !sarg(p, "base_url")) { if (key) PUT("ANTHROPIC_API_KEY=%s", key); }
    else { PUT("ANTHROPIC_BASE_URL=%s", ep); if (key) { PUT("ANTHROPIC_AUTH_TOKEN=%s", key); PUT("ANTHROPIC_API_KEY="); } }
#undef PUT
    aa_buf_free(&b);
    return 0;
}

static void write_provider(aa_jw *w, const char *id, const aj *p) {
    jw_obj(w); jw_kstr(w, "provider_id", id); jw_kstr(w, "kind", aj_str(p, "kind", ""));
    static const char *const F[] = { "base_url", "region", "project_id", "resource", "profile", "key_env", "label", NULL };
    for (int i = 0; F[i]; i++) if (sarg(p, F[i])) jw_kstr(w, F[i], aj_str(p, F[i], ""));
    jw_kbool(w, "key_present", !sarg(p, "key_env") || (getenv(aj_str(p, "key_env", "")) && *getenv(aj_str(p, "key_env", ""))));
    jw_key(w, "endpoints"); jw_obj(w);
    static const char *const AG[] = { "claude", "codex", NULL };
    for (int i = 0; AG[i]; i++) { char ep[300]; if (endpoint(p, AG[i], ep, sizeof ep)) jw_kstr(w, AG[i], ep); }
    jw_end_obj(w); jw_end_obj(w);
}

CMD(c_providers_save) {
    if (!local_person(c)) FAIL(E_DENIED, "providers are set by a person at this computer");
    const char *id = sarg(a, "provider_id"), *kind = sarg(a, "kind");
    if (!word_ok(id)) FAIL(E_INVALID, "provider_id: letters, digits, - _ . (up to 64)");
    const pkind *k = kind_of(kind); if (!k) FAIL(E_INVALID, "kind is one of anthropic, openai, openrouter, vercel, bedrock, vertex, foundry, custom");
    if (sarg(a, "api_key") || sarg(a, "key")) FAIL(E_INVALID, "keys are not stored; put the key in an environment variable and give its name as key_env");
    const char *kn = sarg(a, "key_env");
    if (kn && !env_name_ok(kn)) FAIL(E_INVALID, "key_env is the name of an environment variable (A-Z, 0-9, _), not the key itself");
    const char *url = sarg(a, "base_url");
    if (url && strncmp(url, "https://", 8) && strncmp(url, "http://127.0.0.1", 16) && strncmp(url, "http://localhost", 16)) FAIL(E_INVALID, "base_url must be https:// (or http://localhost for a gateway on this computer)");
    if (url) for (const char *q = url; *q; q++) if ((unsigned char)*q <= ' ' || *q == '@') FAIL(E_INVALID, "base_url has spaces, control characters or credentials in it");
    if (!strcmp(kind, "custom") && !url) FAIL(E_INVALID, "a custom provider needs base_url");
    if ((!strcmp(kind, "bedrock") || !strcmp(kind, "vertex")) && !word_ok(sarg(a, "region"))) FAIL(E_INVALID, "%s needs region", kind);
    if (!strcmp(kind, "vertex") && !word_ok(sarg(a, "project_id"))) FAIL(E_INVALID, "vertex needs project_id");
    if (!strcmp(kind, "foundry") && !word_ok(sarg(a, "resource"))) FAIL(E_INVALID, "foundry needs resource");
    if (sarg(a, "profile") && !word_ok(sarg(a, "profile"))) FAIL(E_INVALID, "profile: letters, digits, - _ .");
    if ((!strcmp(kind, "openrouter") || !strcmp(kind, "vercel") || !strcmp(kind, "openai")) && !kn) FAIL(E_INVALID, "%s needs key_env (the variable holding your key)", kind);
    aj *p = aj_new(AJ_OBJ); aj_set_str(p, "kind", kind);
    static const char *const F[] = { "base_url", "region", "project_id", "resource", "profile", "key_env", "label", NULL };
    for (int i = 0; F[i]; i++) if (sarg(a, F[i])) aj_set_str(p, F[i], sarg(a, F[i]));
    char key[96]; pkey(id, key); aa_host_put(h, AC_COLL_SETTINGS, key, aj_clone(p));
    jw_key(w, "provider"); write_provider(w, id, p); aj_free(p);
    return 0;
}
CMD(c_providers_list) {
    (void)a; (void)err; (void)c;
    aa_coll *st = aa_host_coll(h, AC_COLL_SETTINGS);
    jw_key(w, "providers"); jw_arr(w);
    for (size_t i = 0; i < st->n; i++) if (!strncmp(st->o[i].id, "provider:", 9)) write_provider(w, st->o[i].id + 9, st->o[i].v);
    jw_end_arr(w);
    jw_kstr(w, "default", "the agent's own sign-in (your subscription or key; aer adds no account or proxy)");
    return 0;
}
CMD(c_providers_remove) {
    if (!local_person(c)) FAIL(E_DENIED, "providers are set by a person at this computer");
    const char *id = sarg(a, "provider_id"); char k[96]; if (!word_ok(id)) FAIL(E_INVALID, "provider_id is required");
    pkey(id, k); if (!obj_get(h, AC_COLL_SETTINGS, k)) FAIL(E_NOT_FOUND, "no provider %s", id);
    aa_host_del(h, AC_COLL_SETTINGS, k); jw_kbool(w, "removed", true);
    return 0;
}
/* session.open: check now that the provider serves this agent and its key is present */
int cmd_provider_check(aa_host *h, const char *agent, const char *id, char *ep, size_t n, aa_buf *err) {
    aa_strv tmp = {0}; int r = cmd_provider_env(h, agent, id, &tmp, ep, n, err); aa_strv_free(&tmp);
    return r ? E_UNAVAILABLE : 0;
}
