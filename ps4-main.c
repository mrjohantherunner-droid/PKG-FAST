/*
 * Fast PS4 - etapa 3: pareamento por codigo, recebimento de arquivos e navegacao de pastas.
 * Servidor HTTP na porta 8765. Os avisos aparecem como notificacao na tela do PS4.
 */
#include <stdint.h>
#include <sys/types.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>

#define PORTA 8765
#define BLOCO (4 * 1024 * 1024)
#define MAX_BLOCOS 32768
#define MAX_ENVIOS 4
#define BUF_TOTAL (BLOCO + 16384)

#ifdef TESTE_LINUX
/* Modo de teste no computador (nao usado no PS4) */
#define SO_NIVEL 1
#define SO_REUSO 2
#define SO_ENVIO_TEMPO 21
#define SO_RECEB_TEMPO 20
#define SO_ENVBUF 7
#define SO_RECBUF 8
#define F_ESCRITA 1
#define F_CRIAR 0100
static void avisar(const char *texto) { printf("[AVISO] %s\n", texto); fflush(stdout); }
static void preparar_endereco(unsigned char *a, int porta) {
    memset(a, 0, 16);
    a[0] = 2;
    a[2] = (unsigned char)((porta >> 8) & 0xff);
    a[3] = (unsigned char)(porta & 0xff);
}
#else
/* Valores do FreeBSD, que e o sistema do PS4 */
#define SO_NIVEL 0xffff
#define SO_REUSO 0x0004
#define SO_ENVIO_TEMPO 0x1005
#define SO_RECEB_TEMPO 0x1006
#define SO_ENVBUF 0x1001
#define SO_RECBUF 0x1002
#define F_ESCRITA 0x0001
#define F_CRIAR 0x0200
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    char unused[45];
    char message[3075];
} NotifyRequest;
int sceKernelSendNotificationRequest(int device, NotifyRequest *req, size_t size, int blocking);
#ifdef __cplusplus
}
#endif
static void avisar(const char *texto) {
    NotifyRequest req;
    memset(&req, 0, sizeof(req));
    strncpy(req.message, texto, sizeof(req.message) - 1);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}
/* sockaddr_in no formato FreeBSD: [0]=tamanho [1]=familia [2..3]=porta [4..7]=IP */
static void preparar_endereco(unsigned char *a, int porta) {
    memset(a, 0, 16);
    a[0] = 16;
    a[1] = 2;
    a[2] = (unsigned char)((porta >> 8) & 0xff);
    a[3] = (unsigned char)(porta & 0xff);
}
#endif

typedef struct {
    long tv_sec;
    long tv_usec;
} Tempo;

typedef struct {
    int usado;
    char id[24];
    char parcial[640];
    char destino[640];
    long long tamanho;
    int blocos;
    int recebidos;
    int erro_avisado;
    unsigned char feito[MAX_BLOCOS];
} Envio;

static Envio envios[MAX_ENVIOS];
static unsigned char buf[BUF_TOTAL + 1];
static unsigned char *g_corpo = 0;
static int g_corpo_len = 0;
static char resp[230000];

static char codigo[8];
static int codigo_valido = 0;
static int tentativas = 0;
static long codigo_expira = 0;
static char sessao[24];
static unsigned int semente = 2463534242u;

/* ------------------------------------------------------------ utilitarios */

static long agora(void) { return (long)time(NULL); }

static unsigned int aleatorio(void) {
    semente = semente * 1664525u + 1013904223u;
    return semente >> 8;
}

static void misturar(void) {
    semente ^= (unsigned int)agora() * 2654435761u;
    aleatorio();
}

static long long texto_para_ll(const char *s) {
    long long v = 0;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

static int igual_prefixo(const char *a, const char *prefixo) {
    while (*prefixo) {
        char x = *a, y = *prefixo;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
        a++;
        prefixo++;
    }
    return 1;
}

static int cabecalho(const char *req, const char *nome, char *saida, size_t max) {
    char alvo[48];
    snprintf(alvo, sizeof(alvo), "%s:", nome);
    const char *p = strstr(req, "\r\n");
    while (p) {
        p += 2;
        if (*p == '\r' || *p == 0) break;
        if (igual_prefixo(p, alvo)) {
            p += strlen(alvo);
            while (*p == ' ') p++;
            size_t i = 0;
            while (*p && *p != '\r' && i + 1 < max) saida[i++] = *p++;
            saida[i] = 0;
            return 1;
        }
        p = strstr(p, "\r\n");
    }
    return 0;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* le 4 digitos hexadecimais (\uXXXX); devolve -1 se nao forem validos */
static int hex4(const char *p) {
    int v = 0;
    for (int k = 0; k < 4; k++) {
        int h = hexval(p[k]);
        if (h < 0) return -1;
        v = v * 16 + h;
    }
    return v;
}

static int json_texto(const char *json, const char *chave, char *saida, size_t max) {
    char padrao[48];
    snprintf(padrao, sizeof(padrao), "\"%s\"", chave);
    const char *p = strstr(json, padrao);
    if (!p) return 0;
    p += strlen(padrao);
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 4 < max) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'u' && hex4(p + 1) >= 0) {
                int cp = hex4(p + 1);
                p += 5;
                if (cp < 0x80) {
                    saida[i++] = (char)cp;
                } else if (cp < 0x800) {
                    saida[i++] = (char)(0xC0 | (cp >> 6));
                    saida[i++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    saida[i++] = (char)(0xE0 | (cp >> 12));
                    saida[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    saida[i++] = (char)(0x80 | (cp & 0x3F));
                }
                continue;
            }
        }
        saida[i++] = *p++;
    }
    saida[i] = 0;
    return 1;
}

static int json_numero(const char *json, const char *chave, long long *saida) {
    char padrao[48];
    snprintf(padrao, sizeof(padrao), "\"%s\"", chave);
    const char *p = strstr(json, padrao);
    if (!p) return 0;
    p += strlen(padrao);
    while (*p == ' ' || *p == ':') p++;
    if (*p < '0' || *p > '9') return 0;
    *saida = texto_para_ll(p);
    return 1;
}

static int parametro(const char *caminho, const char *chave, char *saida, size_t max) {
    const char *q = strchr(caminho, '?');
    if (!q) return 0;
    char padrao[40];
    snprintf(padrao, sizeof(padrao), "%s=", chave);
    size_t n = strlen(padrao);
    const char *p = q + 1;
    while (*p) {
        if (strncmp(p, padrao, n) == 0) {
            p += n;
            size_t i = 0;
            while (*p && *p != '&' && i + 1 < max) saida[i++] = *p++;
            saida[i] = 0;
            return 1;
        }
        const char *e = strchr(p, '&');
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static int rota(const char *caminho, const char *alvo) {
    size_t n = strlen(alvo);
    return strncmp(caminho, alvo, n) == 0 && (caminho[n] == 0 || caminho[n] == '?');
}

static void escrever_tudo(int c, const char *dados, size_t len) {
    size_t feito = 0;
    while (feito < len) {
        ssize_t n = write(c, dados + feito, len - feito);
        if (n <= 0) return;
        feito += (size_t)n;
    }
}

static void enviar(int c, int status, const char *tipo, const char *corpo) {
    const char *txt = "OK";
    if (status == 400) txt = "Bad Request";
    else if (status == 403) txt = "Forbidden";
    else if (status == 404) txt = "Not Found";
    else if (status == 410) txt = "Gone";
    else if (status == 413) txt = "Payload Too Large";
    else if (status == 500) txt = "Internal Server Error";
    char cab[256];
    int n = snprintf(cab, sizeof(cab),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
        status, txt, tipo, (int)strlen(corpo));
    if (n > 0) escrever_tudo(c, cab, (size_t)n);
    escrever_tudo(c, corpo, strlen(corpo));
}

static void enviar_json(int c, int status, const char *corpo) {
    enviar(c, status, "application/json", corpo);
}

/* Le o pedido HTTP inteiro (cabecalhos + corpo) para o buffer. 1 = ok, 0 = falha, -1 = grande demais */
static int ler_requisicao(int c) {
    int total = 0, fim = -1;
    while (total < BUF_TOTAL) {
        ssize_t n = read(c, buf + total, (size_t)(BUF_TOTAL - total));
        if (n <= 0) return 0;
        total += (int)n;
        buf[total] = 0;
        char *f = strstr((char *)buf, "\r\n\r\n");
        if (f) {
            fim = (int)(f - (char *)buf) + 4;
            break;
        }
    }
    if (fim < 0) return 0;
    char tmp[32];
    long long len = 0;
    if (cabecalho((char *)buf, "Content-Length", tmp, sizeof(tmp))) len = texto_para_ll(tmp);
    if (len < 0 || len > BLOCO || fim + len > BUF_TOTAL) return -1;
    while (total < fim + (int)len) {
        ssize_t n = read(c, buf + total, (size_t)(fim + (int)len - total));
        if (n <= 0) return 0;
        total += (int)n;
    }
    buf[fim + (int)len] = 0;
    g_corpo = buf + fim;
    g_corpo_len = (int)len;
    return 1;
}

/* ------------------------------------------------------------ arquivos */

static int caminho_seguro(const char *s) {
    if (strstr(s, "..")) return 0;
    return 1;
}

static void criar_pastas(const char *caminho) {
    char tmp[640];
    snprintf(tmp, sizeof(tmp), "%s", caminho);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

static int gravar_bloco(const char *caminho, long long deslocamento, const unsigned char *dados, long len) {
    int fd = open(caminho, F_ESCRITA, 0666);
    if (fd < 0) return 0;
    if (lseek(fd, (off_t)deslocamento, 0) < 0) {
        close(fd);
        return 0;
    }
    long feito = 0;
    while (feito < len) {
        ssize_t n = write(fd, dados + feito, (size_t)(len - feito));
        if (n <= 0) {
            close(fd);
            return 0;
        }
        feito += (long)n;
    }
    close(fd);
    return 1;
}

static void gerar_id(const char *dir, const char *nome, long long tam, char *saida) {
    unsigned long long h = 1469598103934665603ULL;
    const char *partes[2] = {dir, nome};
    for (int k = 0; k < 2; k++) {
        for (const char *p = partes[k]; *p; p++) {
            h ^= (unsigned char)*p;
            h *= 1099511628211ULL;
        }
        h ^= 0x2f;
        h *= 1099511628211ULL;
    }
    h ^= (unsigned long long)tam;
    h *= 1099511628211ULL;
    snprintf(saida, 24, "%08x%08x", (unsigned int)(h >> 32), (unsigned int)(h & 0xffffffffu));
}

static Envio *achar_envio(const char *id) {
    for (int i = 0; i < MAX_ENVIOS; i++) {
        if (envios[i].usado && strcmp(envios[i].id, id) == 0) return &envios[i];
    }
    return 0;
}

/* ------------------------------------------------------------ pastas */

#define MAX_ENTRADAS 1500

typedef struct {
    char nome[256];
    int dir;
} Entrada;

static Entrada entradas[MAX_ENTRADAS];

#ifdef TESTE_LINUX
#include <dirent.h>
static int listar(const char *caminho, int *total) {
    DIR *d = opendir(caminho);
    if (!d) return 0;
    struct dirent *de;
    int n = 0;
    while ((de = readdir(d)) != 0 && n < MAX_ENTRADAS) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        snprintf(entradas[n].nome, sizeof(entradas[n].nome), "%s", de->d_name);
        entradas[n].dir = de->d_type == DT_DIR;
        n++;
    }
    closedir(d);
    *total = n;
    return 1;
}
#else
/* funcao de listar pastas do PS4 (FreeBSD): nome real do simbolo na libkernel */
int fp_getdents(int fd, char *buf, int nbytes) __asm__("getdents");

static char bloco_pasta[16384];

static int listar(const char *caminho, int *total) {
    int fd = open(caminho, 0, 0);
    if (fd < 0) return 0;
    int n = 0;
    for (;;) {
        int lido = fp_getdents(fd, bloco_pasta, (int)sizeof(bloco_pasta));
        if (lido <= 0) break;
        int pos = 0;
        while (pos < lido && n < MAX_ENTRADAS) {
            /* struct dirent do FreeBSD: [0..3]=inode [4..5]=tamanho [6]=tipo [7]=tamanho do nome [8..]=nome */
            unsigned int inode = *(unsigned int *)(bloco_pasta + pos);
            unsigned int reclen = *(unsigned short *)(bloco_pasta + pos + 4);
            unsigned int tipo = *(unsigned char *)(bloco_pasta + pos + 6);
            unsigned int namlen = *(unsigned char *)(bloco_pasta + pos + 7);
            const char *nome = bloco_pasta + pos + 8;
            if (reclen == 0) break;
            int ponto = (namlen == 1 && nome[0] == '.') || (namlen == 2 && nome[0] == '.' && nome[1] == '.');
            if (inode != 0 && !ponto) {
                unsigned int l = namlen < 255 ? namlen : 255;
                memcpy(entradas[n].nome, nome, l);
                entradas[n].nome[l] = 0;
                entradas[n].dir = (tipo == 4);
                n++;
            }
            pos += (int)reclen;
        }
    }
    close(fd);
    *total = n;
    return 1;
}
#endif

static int anexar_json(char *dest, size_t max, const char *src) {
    size_t i = 0;
    for (; *src && i + 8 < max; src++) {
        unsigned char ch = (unsigned char)*src;
        if (ch == '"' || ch == '\\') {
            dest[i++] = '\\';
            dest[i++] = (char)ch;
        } else if (ch < 0x20) {
            i += (size_t)snprintf(dest + i, max - i, "\\u%04x", (unsigned int)ch);
        } else {
            dest[i++] = (char)ch;
        }
    }
    dest[i] = 0;
    return (int)i;
}

/* ------------------------------------------------------------ rotas */

static int autorizado(void) {
    char s[40];
    if (!cabecalho((char *)buf, "X-Session", s, sizeof(s))) return 0;
    return sessao[0] != 0 && strcmp(s, sessao) == 0;
}

static void rota_pair(int c) {
    misturar();
    unsigned int n = (aleatorio() * 31u + aleatorio()) % 10000u;
    snprintf(codigo, sizeof(codigo), "%04u", n);
    codigo_valido = 1;
    tentativas = 3;
    codigo_expira = agora() + 120;
    char msg[128];
    snprintf(msg, sizeof(msg), "Fast PS4: codigo de pareamento %s (vale 2 minutos)", codigo);
    avisar(msg);
    enviar_json(c, 200, "{\"ok\":true}");
}

static void rota_confirm(int c) {
    char digitado[16];
    digitado[0] = 0;
    json_texto((const char *)g_corpo, "code", digitado, sizeof(digitado));
    if (!codigo_valido) {
        enviar_json(c, 410, "{\"error\":\"sem codigo ativo\"}");
        return;
    }
    if (agora() > codigo_expira) {
        codigo_valido = 0;
        enviar_json(c, 410, "{\"error\":\"codigo expirado\"}");
        return;
    }
    if (strcmp(digitado, codigo) == 0) {
        codigo_valido = 0;
        misturar();
        snprintf(sessao, sizeof(sessao), "%08x%08x", aleatorio(), aleatorio());
        char corpo[96];
        snprintf(corpo, sizeof(corpo), "{\"session\":\"%s\"}", sessao);
        enviar_json(c, 200, corpo);
        avisar("Fast PS4: celular conectado");
        return;
    }
    tentativas--;
    if (tentativas <= 0) codigo_valido = 0;
    char corpo[48];
    snprintf(corpo, sizeof(corpo), "{\"left\":%d}", tentativas > 0 ? tentativas : 0);
    enviar_json(c, 403, corpo);
}

static void rota_upload_init(int c) {
    char dir[420], nome[160];
    long long tam = 0;
    dir[0] = 0;
    nome[0] = 0;
    const char *json = (const char *)g_corpo;
    if (!json_texto(json, "dir", dir, sizeof(dir)) || !json_texto(json, "name", nome, sizeof(nome)) ||
        !json_numero(json, "size", &tam)) {
        enviar_json(c, 400, "{\"error\":\"dados invalidos\"}");
        return;
    }
    if (dir[0] != '/' || !caminho_seguro(dir) || nome[0] == 0 || strchr(nome, '/') || !caminho_seguro(nome) ||
        tam <= 0) {
        enviar_json(c, 400, "{\"error\":\"caminho invalido\"}");
        return;
    }
    long long blocos = (tam + BLOCO - 1) / BLOCO;
    if (blocos > MAX_BLOCOS) {
        enviar_json(c, 400, "{\"error\":\"arquivo grande demais\"}");
        return;
    }
    size_t tl = strlen(dir);
    while (tl > 1 && dir[tl - 1] == '/') dir[--tl] = 0;

    char id[24];
    gerar_id(dir, nome, tam, id);
    Envio *e = achar_envio(id);
    int retomando = e != 0;
    if (!e) {
        for (int i = 0; i < MAX_ENVIOS; i++) {
            if (!envios[i].usado) {
                e = &envios[i];
                break;
            }
        }
        if (!e) e = &envios[0];
        memset(e, 0, sizeof(Envio));
        e->usado = 1;
        snprintf(e->id, sizeof(e->id), "%s", id);
        snprintf(e->destino, sizeof(e->destino), "%s/%s", dir, nome);
        snprintf(e->parcial, sizeof(e->parcial), "%s/%s.part", dir, nome);
        e->tamanho = tam;
        e->blocos = (int)blocos;
        criar_pastas(dir);
        int fd = open(e->parcial, F_ESCRITA | F_CRIAR, 0666);
        if (fd < 0) {
            e->usado = 0;
            char msg[760];
            snprintf(msg, sizeof(msg), "Fast PS4: ERRO - nao consegui criar o arquivo em %s", dir);
            avisar(msg);
            enviar_json(c, 500, "{\"error\":\"nao foi possivel criar o arquivo\"}");
            return;
        }
        close(fd);
    }
    char msg[760];
    snprintf(msg, sizeof(msg), retomando ? "Fast PS4: retomando %s" : "Fast PS4: recebendo %s", nome);
    avisar(msg);

    int pos = snprintf(resp, sizeof(resp), "{\"id\":\"%s\",\"chunk\":%d,\"done\":[", e->id, BLOCO);
    int primeiro = 1;
    for (int i = 0; i < e->blocos && pos < (int)sizeof(resp) - 16; i++) {
        if (e->feito[i]) {
            pos += snprintf(resp + pos, sizeof(resp) - (size_t)pos, primeiro ? "%d" : ",%d", i);
            primeiro = 0;
        }
    }
    snprintf(resp + pos, sizeof(resp) - (size_t)pos, "]}");
    enviar_json(c, 200, resp);
}

static void rota_upload_chunk(int c, const char *caminho) {
    char id[24], idx[16];
    if (!parametro(caminho, "id", id, sizeof(id)) || !parametro(caminho, "i", idx, sizeof(idx))) {
        enviar_json(c, 400, "{\"error\":\"parametros\"}");
        return;
    }
    Envio *e = achar_envio(id);
    int i = (int)texto_para_ll(idx);
    if (!e || i < 0 || i >= e->blocos) {
        enviar_json(c, 404, "{\"error\":\"envio desconhecido\"}");
        return;
    }
    long long inicio = (long long)i * BLOCO;
    long long esperado = e->tamanho - inicio;
    if (esperado > BLOCO) esperado = BLOCO;
    if (g_corpo_len != (int)esperado) {
        enviar_json(c, 400, "{\"error\":\"tamanho do bloco\"}");
        return;
    }
    if (!gravar_bloco(e->parcial, inicio, g_corpo, g_corpo_len)) {
        if (!e->erro_avisado) {
            e->erro_avisado = 1;
            char msg[760];
            snprintf(msg, sizeof(msg), "Fast PS4: ERRO ao gravar em %s", e->parcial);
            avisar(msg);
        }
        enviar_json(c, 500, "{\"error\":\"falha ao gravar\"}");
        return;
    }
    if (!e->feito[i]) {
        e->feito[i] = 1;
        e->recebidos++;
    }
    enviar_json(c, 200, "{\"ok\":true}");
}

static void rota_upload_finish(int c) {
    char id[24];
    id[0] = 0;
    json_texto((const char *)g_corpo, "id", id, sizeof(id));
    Envio *e = achar_envio(id);
    if (!e) {
        enviar_json(c, 404, "{\"error\":\"envio desconhecido\"}");
        return;
    }
    if (e->recebidos < e->blocos) {
        enviar_json(c, 400, "{\"error\":\"faltam blocos\"}");
        return;
    }
    if (rename(e->parcial, e->destino) != 0) {
        avisar("Fast PS4: ERRO ao finalizar o arquivo");
        enviar_json(c, 500, "{\"error\":\"falha ao renomear\"}");
        return;
    }
    char msg[760];
    snprintf(msg, sizeof(msg), "Fast PS4: arquivo salvo em %s", e->destino);
    avisar(msg);
    e->usado = 0;
    enviar_json(c, 200, "{\"ok\":true}");
}

static void rota_list(int c) {
    char caminho[520];
    caminho[0] = 0;
    json_texto((const char *)g_corpo, "path", caminho, sizeof(caminho));
    if (caminho[0] != '/' || !caminho_seguro(caminho)) {
        enviar_json(c, 400, "{\"error\":\"caminho invalido\"}");
        return;
    }
    int total = 0;
    if (!listar(caminho, &total)) {
        enviar_json(c, 404, "{\"error\":\"nao foi possivel abrir a pasta\"}");
        return;
    }
    size_t max = sizeof(resp);
    int pos = snprintf(resp, max, "{\"path\":\"");
    pos += anexar_json(resp + pos, max - (size_t)pos, caminho);
    pos += snprintf(resp + pos, max - (size_t)pos, "\",\"entries\":[");
    int truncado = 0;
    for (int i = 0; i < total; i++) {
        if ((size_t)pos + 700 > max) {
            truncado = 1;
            break;
        }
        pos += snprintf(resp + pos, max - (size_t)pos, "%s{\"n\":\"", i ? "," : "");
        pos += anexar_json(resp + pos, max - (size_t)pos, entradas[i].nome);
        pos += snprintf(resp + pos, max - (size_t)pos, "\",\"d\":%d}", entradas[i].dir ? 1 : 0);
    }
    snprintf(resp + pos, max - (size_t)pos, "],\"truncated\":%s}", truncado ? "true" : "false");
    enviar_json(c, 200, resp);
}

static void rota_mkdir(int c) {
    char caminho[520];
    caminho[0] = 0;
    json_texto((const char *)g_corpo, "path", caminho, sizeof(caminho));
    if (caminho[0] != '/' || !caminho_seguro(caminho) || strlen(caminho) > 500) {
        enviar_json(c, 400, "{\"error\":\"caminho invalido\"}");
        return;
    }
    criar_pastas(caminho);
    int fd = open(caminho, 0, 0);
    if (fd < 0) {
        enviar_json(c, 500, "{\"error\":\"nao foi possivel criar a pasta\"}");
        return;
    }
    close(fd);
    enviar_json(c, 200, "{\"ok\":true}");
}

static void ajustar_buffers(int s) {
    int tamanhos[3] = {1048576, 524288, 262144};
    for (int k = 0; k < 3; k++) {
        if (setsockopt(s, SO_NIVEL, SO_RECBUF, &tamanhos[k], sizeof(int)) == 0) break;
    }
    for (int k = 0; k < 3; k++) {
        if (setsockopt(s, SO_NIVEL, SO_ENVBUF, &tamanhos[k], sizeof(int)) == 0) break;
    }
}

static const char PAGINA[] =
    "<!doctype html><html lang=\"pt-BR\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Fast PS4</title><style>"
    "body{margin:0;min-height:100vh;display:flex;flex-direction:column;"
    "align-items:center;justify-content:center;background:#0E1330;color:#F2F4FF;"
    "font-family:sans-serif;text-align:center;padding:24px}"
    "h1{font-size:2.4rem;margin:12px 0 4px}"
    "p{color:#99A3D1;margin:4px 0}"
    ".raio{font-size:4rem;color:#FFC933}"
    ".ok{color:#3DDC97;font-weight:bold;margin-top:18px}"
    "</style></head><body>"
    "<div class=\"raio\">&#9889;</div><h1>Fast PS4</h1>"
    "<p>O servidor est&aacute; ativo no seu PS4.</p>"
    "<p class=\"ok\">Conex&atilde;o funcionando</p>"
    "</body></html>";

static void tratar(int c) {
    int r = ler_requisicao(c);
    if (r == 0) return;
    if (r < 0) {
        enviar_json(c, 413, "{\"error\":\"pedido grande demais\"}");
        return;
    }
    char metodo[8], caminho[512];
    metodo[0] = 0;
    caminho[0] = 0;
    if (sscanf((char *)buf, "%7s %511s", metodo, caminho) != 2) {
        enviar_json(c, 400, "{\"error\":\"pedido invalido\"}");
        return;
    }
    int post = strcmp(metodo, "POST") == 0;
    int put = strcmp(metodo, "PUT") == 0;

    if (post && rota(caminho, "/pair")) {
        rota_pair(c);
    } else if (post && rota(caminho, "/confirm")) {
        rota_confirm(c);
    } else if (post && rota(caminho, "/upload/init")) {
        if (!autorizado()) enviar_json(c, 403, "{\"error\":\"nao autorizado\"}");
        else rota_upload_init(c);
    } else if (put && rota(caminho, "/upload/chunk")) {
        if (!autorizado()) enviar_json(c, 403, "{\"error\":\"nao autorizado\"}");
        else rota_upload_chunk(c, caminho);
    } else if (post && rota(caminho, "/upload/finish")) {
        if (!autorizado()) enviar_json(c, 403, "{\"error\":\"nao autorizado\"}");
        else rota_upload_finish(c);
    } else if (post && rota(caminho, "/list")) {
        if (!autorizado()) enviar_json(c, 403, "{\"error\":\"nao autorizado\"}");
        else rota_list(c);
    } else if (post && rota(caminho, "/mkdir")) {
        if (!autorizado()) enviar_json(c, 403, "{\"error\":\"nao autorizado\"}");
        else rota_mkdir(c);
    } else if ((put || post) && rota(caminho, "/speedtest")) {
        if (!autorizado()) enviar_json(c, 403, "{\"error\":\"nao autorizado\"}");
        else enviar_json(c, 200, "{\"ok\":true}");
    } else if (rota(caminho, "/ping")) {
        enviar_json(c, 200, "{\"app\":\"Fast PS4\",\"ok\":true}");
    } else {
        enviar(c, 200, "text/html; charset=utf-8", PAGINA);
    }
}

int main(void) {
    char msg[128];
    avisar("Fast PS4: app iniciado");

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        snprintf(msg, sizeof(msg), "Fast PS4: ERRO ao criar socket (%d)", srv);
        avisar(msg);
        for (;;) sleep(5);
    }
    int sim = 1;
    setsockopt(srv, SO_NIVEL, SO_REUSO, &sim, sizeof(sim));
    ajustar_buffers(srv);

    unsigned char addr[16];
    preparar_endereco(addr, PORTA);
    int rb = bind(srv, (struct sockaddr *)addr, 16);
    if (rb < 0) {
        snprintf(msg, sizeof(msg), "Fast PS4: ERRO no bind (%d)", rb);
        avisar(msg);
        for (;;) sleep(5);
    }
    int rl = listen(srv, 16);
    if (rl < 0) {
        snprintf(msg, sizeof(msg), "Fast PS4: ERRO no listen (%d)", rl);
        avisar(msg);
        for (;;) sleep(5);
    }
    snprintf(msg, sizeof(msg), "Fast PS4: servidor ativo na porta %d", PORTA);
    avisar(msg);

    for (;;) {
        int c = accept(srv, 0, 0);
        if (c < 0) {
            sleep(1);
            continue;
        }
        Tempo tv;
        tv.tv_sec = 10;
        tv.tv_usec = 0;
        setsockopt(c, SO_NIVEL, SO_RECEB_TEMPO, &tv, sizeof(tv));
        setsockopt(c, SO_NIVEL, SO_ENVIO_TEMPO, &tv, sizeof(tv));
        ajustar_buffers(c);
        tratar(c);
        close(c);
    }
    return 0;
}
