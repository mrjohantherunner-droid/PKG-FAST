/*
 * Fast PS4 - v0.12
 * Servidor HTTP na porta 8765 com varias conexoes de verdade ao mesmo tempo, pareamento por
 * codigo ou QR code, envio de arquivos com retomada, pastas e download em segundo plano (BGFT).
 * Os avisos aparecem como notificacao e na tela do app no PS4.
 *
 * Travas (sempre pegar nesta ordem, para nunca travar uma na outra):
 *   T_OPER    comecar, finalizar, cancelar e salvar o estado de um envio
 *   T_DISCO   um bloco de 4 MB gravado por vez (o HD rende mais assim)
 *   T_SISTEMA abrir/listar/renomear arquivos e pedir permissao ao GoldHEN
 *   T_ESTADO  leitura e escrita rapida das tabelas (nada demorado aqui dentro)
 */
#include <stdint.h>
#include <sys/types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>

#define VERSAO "0.12"
#define API 2
#define USAR_STATFS 1

#define PORTA 8765
#define BLOCO (4 * 1024 * 1024)
#define MAX_BLOCOS 32768
#define MAX_ENVIOS 8
#define MAX_CONEXOES 24
#define MAX_CONEXOES_IP 14
#define MAX_BUFFERS 8
#define MAX_SESSOES 8
#define MAX_PARES 16
#define TAM_REQ 16384
#define TAM_RESP 65536

typedef unsigned int IP; /* a.b.c.d com "a" no byte mais alto */

#ifdef TESTE_LINUX
/* ---------------- modo de teste no computador (nao usado no PS4) */
#include <pthread.h>
#include <signal.h>
#define SO_NIVEL 1
#define SO_REUSO 2
#define SO_ENVIO_TEMPO 21
#define SO_RECEB_TEMPO 20
#define SO_ENVBUF 7
#define SO_RECBUF 8
#define F_ESCRITA 1
#define F_CRIAR 0100
#define F_ZERAR 01000
#define RAIZ_TESTE "/tmp/ps4raiz"
typedef pthread_mutex_t Trava;
static void trava_criar(Trava *t) { pthread_mutex_init(t, 0); }
static void travar(Trava *t) { pthread_mutex_lock(t); }
static void soltar(Trava *t) { pthread_mutex_unlock(t); }
static int nova_thread(void *(*f)(void *), void *arg) {
    pthread_t t;
    return pthread_create(&t, 0, f, arg);
}
static void avisar(const char *texto) { printf("[AVISO] %s\n", texto); fflush(stdout); }
static void preparar_endereco(unsigned char *a, int porta) {
    memset(a, 0, 16);
    a[0] = 2;
    a[2] = (unsigned char)((porta >> 8) & 0xff);
    a[3] = (unsigned char)(porta & 0xff);
}
#else
/* ---------------- PS4: valores do FreeBSD, que e o sistema dele */
#define SO_NIVEL 0xffff
#define SO_REUSO 0x0004
#define SO_ENVIO_TEMPO 0x1005
#define SO_RECEB_TEMPO 0x1006
#define SO_ENVBUF 0x1001
#define SO_RECBUF 0x1002
#define SO_SEM_SINAL 0x0800
#define F_ESCRITA 0x0001
#define F_CRIAR 0x0200
#define F_ZERAR 0x0400
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    char unused[45];
    char message[3075];
} NotifyRequest;
int sceKernelSendNotificationRequest(int device, NotifyRequest *req, size_t size, int blocking);
int sceKernelLoadStartModule(const char *path, size_t args, const void *argp, unsigned int flags, void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);
int scePthreadCreate(void **thread, void *const *attr, void *(*fn)(void *), void *arg, const char *name);
int scePthreadAttrInit(void **attr);
int scePthreadAttrSetstacksize(void **attr, size_t size);
int scePthreadMutexInit(void **m, void *const *attr, const char *name);
int scePthreadMutexLock(void **m);
int scePthreadMutexUnlock(void **m);
#ifdef COM_TELA
int sceKernelAllocateDirectMemory(off_t ini, off_t fim, size_t tam, size_t alinhar, int tipo, off_t *saida);
int sceKernelMapDirectMemory(void **end, size_t tam, int prot, int flags, off_t fisico, size_t alinhar);
size_t sceKernelGetDirectMemorySize(void);
int sceVideoOutOpen(int usuario, int barramento, int indice, const void *param);
int sceVideoOutRegisterBuffers(int video, int inicio, void *const *buffers, int n, const void *atributo);
int sceVideoOutSubmitFlip(int video, int indice, unsigned int modo, int64_t arg);
void sceVideoOutSetBufferAttribute(void *a, unsigned int formato, unsigned int tile, unsigned int aspecto,
                                   unsigned int larg, unsigned int alt, unsigned int passo);
int sceVideoOutSetFlipRate(int video, int taxa);
#endif
#ifdef __cplusplus
}
#endif
typedef void *Trava;
static void trava_criar(Trava *t) { *t = 0; scePthreadMutexInit(t, 0, "fastps4"); }
static void travar(Trava *t) { scePthreadMutexLock(t); }
static void soltar(Trava *t) { scePthreadMutexUnlock(t); }
static int nova_thread(void *(*f)(void *), void *arg) {
    void *t = 0, *attr = 0;
    if (scePthreadAttrInit(&attr) == 0) {
        scePthreadAttrSetstacksize(&attr, 512 * 1024);
        if (scePthreadCreate(&t, &attr, f, arg, "fastps4") == 0) return 0;
    }
    return scePthreadCreate(&t, 0, f, arg, "fastps4");
}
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

/* Um envio em andamento ou pausado. O mesmo conteudo fica no HD em "<arquivo>.part.info". */
typedef struct {
    int usado;
    int cancelado;
    int emuso;       /* blocos sendo gravados neste instante */
    int sujo;        /* mudou desde a ultima gravacao do .info */
    int sobrescrever;
    int erro_avisado;
    IP dono;
    long visto;      /* ultima atividade */
    long salvo;      /* ultima gravacao do .info */
    char id[24];
    char fp[72];     /* impressao digital do arquivo no celular */
    char nome[244];
    char parcial[700];
    char destino[700];
    char info[700];
    long long tamanho;
    int blocos;
    int recebidos;
    unsigned char feito[MAX_BLOCOS / 8];
} Envio;

typedef struct {
    int usado;
    IP ip;
    long visto;
    char chave[36];
} Sessao;

/* Pareamento em andamento de um aparelho */
typedef struct {
    int usado;
    IP ip;
    int valido;
    int viaqr;
    int erros;       /* erros somados; pedir outro codigo NAO zera */
    int nivel;       /* quantas vezes ja foi bloqueado */
    char codigo[8];
    long expira;
    long bloqueado;  /* ate quando fica bloqueado */
    long visto;
    long avisado;
} Par;

/* Uma conexao: cada uma tem a sua thread e a sua memoria */
typedef struct {
    int fd;
    IP ip;
    int manter;      /* deixar a conexao aberta para o proximo pedido */
    int na_mao;      /* bytes do corpo que ja vieram junto com o cabecalho */
    int resta;       /* bytes do corpo que ainda nao foram lidos */
    char *corpo;
    char metodo[8];
    char caminho[512];
    char req[TAM_REQ + 1];
    char resp[TAM_RESP];
} Conexao;

static Trava T_OPER, T_DISCO, T_SISTEMA, T_ESTADO;
static Envio envios[MAX_ENVIOS];
static Sessao sessoes[MAX_SESSOES];
static Par pares[MAX_PARES];
static Conexao conexoes[MAX_CONEXOES];
static unsigned char buffer0[BLOCO];
static unsigned char *buffers[MAX_BUFFERS];
static int buffer_livre[MAX_BUFFERS];
static int total_buffers = 0;
static char concluidos[4][24];
static int concluido_pos = 0;
static int servidor = -1;
static char token_qr[36];
static IP meu_ip = 0;
static int erros_gerais = 0;      /* erros de codigo de todos os aparelhos somados */
static long erros_desde = 0;
static long manual_bloqueado = 0;
static volatile int tela_mudou = 1;
static int tela_ativa = 0;
static char ultimo_aviso[200];

/* ------------------------------------------------------------ utilitarios */

static long agora(void) { return (long)time(NULL); }

static void avisar_tudo(const char *texto) {
    avisar(texto);
    const char *t = strncmp(texto, "Fast PS4: ", 10) == 0 ? texto + 10 : texto;
    travar(&T_ESTADO);
    snprintf(ultimo_aviso, sizeof(ultimo_aviso), "%s", t);
    tela_mudou = 1;
    soltar(&T_ESTADO);
}

/* SHA-256, usado para gerar codigos e chaves imprevisiveis */
static unsigned int rotd(unsigned int x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256(const unsigned char *dados, size_t len, unsigned char *saida) {
    static const unsigned int K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    unsigned int h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    size_t total = ((len + 8) / 64 + 1) * 64;
    unsigned long long bits = (unsigned long long)len * 8;
    for (size_t b = 0; b < total; b += 64) {
        unsigned int w[64];
        for (int i = 0; i < 64; i++) {
            size_t p = b + (size_t)i;
            unsigned int v = 0;
            if (p < len) v = dados[p];
            else if (p == len) v = 0x80;
            else if (p >= total - 8) v = (unsigned int)((bits >> (8 * (total - 1 - p))) & 0xff);
            if (i % 4 == 0) w[i / 4] = 0;
            w[i / 4] = (w[i / 4] << 8) | v;
        }
        for (int i = 16; i < 64; i++) {
            unsigned int s0 = rotd(w[i-15], 7) ^ rotd(w[i-15], 18) ^ (w[i-15] >> 3);
            unsigned int s1 = rotd(w[i-2], 17) ^ rotd(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        unsigned int v[8];
        for (int i = 0; i < 8; i++) v[i] = h[i];
        for (int i = 0; i < 64; i++) {
            unsigned int s1 = rotd(v[4], 6) ^ rotd(v[4], 11) ^ rotd(v[4], 25);
            unsigned int t1 = v[7] + s1 + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K[i] + w[i];
            unsigned int s0 = rotd(v[0], 2) ^ rotd(v[0], 13) ^ rotd(v[0], 22);
            unsigned int t2 = s0 + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
            for (int k = 7; k > 0; k--) v[k] = v[k-1];
            v[4] += t1;
            v[0] = t1 + t2;
        }
        for (int i = 0; i < 8; i++) h[i] += v[i];
    }
    for (int i = 0; i < 32; i++) saida[i] = (unsigned char)(h[i / 4] >> (24 - 8 * (i % 4)));
}

static unsigned char acaso[80]; /* 32 de estado + 48 de ruido novo; protegido por T_ESTADO */

static unsigned long long ciclos(void) {
    unsigned int a, d;
    __asm__ volatile("rdtsc" : "=a"(a), "=d"(d));
    return ((unsigned long long)d << 32) | a;
}

/* Mistura o contador de ciclos do processador (bilhoes por segundo) no momento de cada pedido */
static void misturar_acaso(const void *extra, size_t n) {
    unsigned long long c = ciclos();
    memset(acaso + 32, 0, 48);
    memcpy(acaso + 32, &c, 8);
    if (n > 32) n = 32;
    if (extra) memcpy(acaso + 40, extra, n);
    c = ciclos();
    memcpy(acaso + 72, &c, 8);
    unsigned char h[32];
    sha256(acaso, sizeof(acaso), h);
    memcpy(acaso, h, 32);
}

static void iniciar_acaso(void) {
    unsigned char r[32];
    int fd = open("/dev/urandom", 0, 0);
    if (fd >= 0) {
        if (read(fd, r, 32) > 0) misturar_acaso(r, 32);
        close(fd);
    }
    long t = agora();
    misturar_acaso(&t, sizeof(t));
    for (int i = 0; i < 64; i++) {
        usleep(50); /* o tempo exato de cada espera varia e entra na mistura */
        misturar_acaso(0, 0);
    }
}

/* chamar com T_ESTADO */
static void sortear(unsigned char *saida, int n) {
    unsigned char tmp[33], h[32];
    misturar_acaso(0, 0);
    memcpy(tmp, acaso, 32);
    tmp[32] = 1;
    sha256(tmp, 33, h);
    memcpy(saida, h, (size_t)n);
    misturar_acaso(0, 0);
}

static void sortear_chave(char *saida) {
    unsigned char r[16];
    sortear(r, 16);
    for (int i = 0; i < 16; i++) snprintf(saida + i * 2, 3, "%02x", r[i]);
}

static void sortear_token(void) {
    sortear_chave(token_qr);
    token_qr[16] = 0; /* 64 bits bastam e deixam o QR menor */
    tela_mudou = 1;
}

/* Compara sem revelar, pelo tempo, quantos caracteres estavam certos */
static int iguais(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb || la == 0) return 0;
    unsigned char d = 0;
    for (size_t i = 0; i < la; i++) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

static long long texto_para_ll(const char *s) {
    long long v = 0;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') {
        if (v > 900000000000000000LL) return -1;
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

/* Acha "chave": no JSON e devolve o ponteiro para o valor */
static const char *json_valor(const char *json, const char *chave) {
    char padrao[48];
    snprintf(padrao, sizeof(padrao), "\"%s\"", chave);
    const char *p = json;
    while ((p = strstr(p, padrao)) != 0) {
        p += strlen(padrao);
        while (*p == ' ') p++;
        if (*p == ':') {
            p++;
            while (*p == ' ') p++;
            return p;
        }
    }
    return 0;
}

/* 1 = ok, 0 = nao tem, -1 = comprido demais (nunca corta em silencio) */
static int json_texto(const char *json, const char *chave, char *saida, size_t max) {
    saida[0] = 0;
    const char *p = json_valor(json, chave);
    if (!p || *p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"') {
        if (i + 5 >= max) {
            saida[0] = 0;
            return -1;
        }
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'u' && hex4(p + 1) >= 0) {
                int cp = hex4(p + 1);
                p += 5;
                if (cp >= 0xD800 && cp < 0xDC00 && p[0] == '\\' && p[1] == 'u') {
                    int baixo = hex4(p + 2);
                    if (baixo >= 0xDC00 && baixo < 0xE000) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (baixo - 0xDC00);
                        p += 6;
                    }
                }
                if (cp == 0) return -1;
                if (cp < 0x80) {
                    saida[i++] = (char)cp;
                } else if (cp < 0x800) {
                    saida[i++] = (char)(0xC0 | (cp >> 6));
                    saida[i++] = (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    saida[i++] = (char)(0xE0 | (cp >> 12));
                    saida[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    saida[i++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    saida[i++] = (char)(0xF0 | (cp >> 18));
                    saida[i++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    saida[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    saida[i++] = (char)(0x80 | (cp & 0x3F));
                }
                continue;
            }
            if (*p == 'n' || *p == 'r' || *p == 't') {
                saida[i++] = ' ';
                p++;
                continue;
            }
        }
        saida[i++] = *p++;
    }
    saida[i] = 0;
    return 1;
}

static int json_numero(const char *json, const char *chave, long long *saida) {
    const char *p = json_valor(json, chave);
    if (!p || *p < '0' || *p > '9') return 0;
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

/* ------------------------------------------------------------ rede */

static int escrever_tudo(int c, const char *dados, size_t len) {
    size_t feito = 0;
    while (feito < len) {
        ssize_t n = write(c, dados + feito, len - feito);
        if (n <= 0) return 0;
        feito += (size_t)n;
    }
    return 1;
}

static void enviar(Conexao *x, int status, const char *tipo, const char *corpo) {
    const char *txt = "OK";
    if (status == 400) txt = "Bad Request";
    else if (status == 401) txt = "Unauthorized";
    else if (status == 403) txt = "Forbidden";
    else if (status == 404) txt = "Not Found";
    else if (status == 409) txt = "Conflict";
    else if (status == 410) txt = "Gone";
    else if (status == 413) txt = "Payload Too Large";
    else if (status == 429) txt = "Too Many Requests";
    else if (status == 500) txt = "Internal Server Error";
    else if (status == 503) txt = "Service Unavailable";
    /* se o corpo do pedido nao foi lido ate o fim, a conexao nao pode ser reaproveitada */
    if (x->resta > 0) x->manter = 0;
    char cab[1500];
    size_t len = strlen(corpo);
    int n = snprintf(cab, 256,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %d\r\nConnection: %s\r\n\r\n",
        status, txt, tipo, (int)len, x->manter ? "keep-alive" : "close");
    /* resposta curta vai num pacote so: em dois, a rede pode esperar 40 ms entre um e outro */
    size_t junto = len <= 1200 ? len : 0;
    memcpy(cab + n, corpo, junto);
    if (!escrever_tudo(x->fd, cab, (size_t)n + junto) || !escrever_tudo(x->fd, corpo + junto, len - junto)) {
        x->manter = 0;
        x->resta = 0;
    }
}

static void enviar_json(Conexao *x, int status, const char *corpo) {
    enviar(x, status, "application/json", corpo);
}

static void erro_json(Conexao *x, int status, const char *codigo) {
    char corpo[96];
    snprintf(corpo, sizeof(corpo), "{\"error\":\"%s\"}", codigo);
    enviar_json(x, status, corpo);
}

/* Le o cabecalho do pedido. 1 = ok, 0 = conexao encerrada, -1 = pedido invalido */
static int ler_cabecalho(Conexao *x) {
    int total = 0;
    x->na_mao = x->resta = 0;
    x->corpo = 0;
    long limite = 0;
    for (;;) {
        x->req[total] = 0;
        char *f = total > 0 ? strstr(x->req, "\r\n\r\n") : 0;
        if (f) {
            int fim = (int)(f - x->req) + 4;
            char tmp[32];
            long long len = 0;
            f[2] = 0; /* os cabecalhos terminam aqui para as buscas de texto */
            if (cabecalho(x->req, "Content-Length", tmp, sizeof(tmp))) len = texto_para_ll(tmp);
            if (len < 0 || len > BLOCO) return -1;
            x->corpo = x->req + fim;
            int veio = total - fim;
            x->na_mao = veio < (int)len ? veio : (int)len;
            x->resta = (int)len - x->na_mao;
            int i = 0, j = 0;
            const char *p = x->req;
            while (*p && *p != ' ' && i < 7) x->metodo[i++] = *p++;
            x->metodo[i] = 0;
            if (*p != ' ') return -1;
            p++;
            while (*p && *p != ' ' && *p != '\r' && j < 511) x->caminho[j++] = *p++;
            x->caminho[j] = 0;
            if (*p != ' ') return -1;
            p++;
            x->manter = strncmp(p, "HTTP/1.1", 8) == 0;
            if (cabecalho(x->req, "Connection", tmp, sizeof(tmp)) && igual_prefixo(tmp, "close")) x->manter = 0;
            if (veio > x->na_mao) x->manter = 0; /* pedidos emendados: o app nunca faz isso */
            return 1;
        }
        if (total >= TAM_REQ) return -1;
        ssize_t n = read(x->fd, x->req + total, (size_t)(TAM_REQ - total));
        if (n <= 0) return 0;
        total += (int)n;
        long t = agora();
        if (!limite) limite = t + 10;
        else if (t > limite) return 0; /* manda o cabecalho a conta-gotas: desiste */
    }
}

/* Le o corpo inteiro para "destino" (ou joga fora, se destino == 0) */
static int ler_corpo(Conexao *x, unsigned char *destino, int limite_s) {
    int pos = x->na_mao;
    if (destino && destino != (unsigned char *)x->corpo && pos > 0) memcpy(destino, x->corpo, (size_t)pos);
    long limite = agora() + limite_s;
    char lixo[8192];
    while (x->resta > 0) {
        int quero = x->resta;
        if (!destino && quero > (int)sizeof(lixo)) quero = (int)sizeof(lixo);
        ssize_t n = read(x->fd, destino ? (char *)destino + pos : lixo, (size_t)quero);
        if (n <= 0 || agora() > limite) {
            x->manter = 0;
            return 0;
        }
        pos += (int)n;
        x->resta -= (int)n;
    }
    return 1;
}

/* Corpo pequeno (JSON): completa dentro do proprio buffer da conexao */
static int ler_json(Conexao *x) {
    int espaco = TAM_REQ - (int)(x->corpo - x->req);
    int len = x->na_mao + x->resta;
    if (len > espaco) return 0;
    if (!ler_corpo(x, (unsigned char *)x->corpo, 10)) return 0;
    x->corpo[len] = 0;
    return 1;
}

/* ------------------------------------------------------------ GoldHEN e modulos do sistema */

#ifndef TESTE_LINUX
/* comandos do GoldHEN (syscall 500), os mesmos do GoldHEN Plugins SDK */
#define GOLDHEN_JAILBREAK 2
#define GOLDHEN_UNJAILBREAK 3

typedef struct {
    uint32_t uid, ruid, rgid, groups;
    uint64_t paid;
    uint64_t caps[2];
    void *prison;
    void *cdir, *jdir, *rdir;
} CredencialSalva;

/* chamar sempre com T_SISTEMA: muda a permissao do processo inteiro por um instante */
static int goldhen(long cmd, void *dados) {
    long ret, a1 = cmd, a2 = (long)dados;
    unsigned char erro;
    __asm__ volatile(
        "syscall\n\tsetc %1"
        : "=a"(ret), "=q"(erro), "+D"(a1), "+S"(a2)
        : "0"(500L)
        : "rcx", "rdx", "r8", "r9", "r10", "r11", "memory", "cc");
    return erro ? -(int)ret : (int)ret;
}
#endif

/* ------------------------------------------------------------ caminhos permitidos */

/* Tira barras repetidas e a do fim. 0 = caminho invalido (nao comeca com /, tem "." ou "..", etc.) */
static int normalizar(char *s) {
    if (s[0] != '/') return 0;
    char *d = s;
    const char *p = s;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *ini = p;
        while (*p && *p != '/') {
            if ((unsigned char)*p < 0x20) return 0;
            p++;
        }
        size_t n = (size_t)(p - ini);
        if ((n == 1 && ini[0] == '.') || (n == 2 && ini[0] == '.' && ini[1] == '.')) return 0;
        *d++ = '/';
        memmove(d, ini, n);
        d += n;
    }
    if (d == s) *d++ = '/';
    *d = 0;
    return 1;
}

static int dentro(const char *caminho, const char *raiz) {
    size_t n = strlen(raiz);
    return strncmp(caminho, raiz, n) == 0 && (caminho[n] == 0 || caminho[n] == '/');
}

/* So estas pastas podem ser abertas ou gravadas. O sistema do PS4 fica fora do alcance. */
static int permitido(const char *caminho) {
    if (dentro(caminho, "/data") || dentro(caminho, "/user/data")) return 1;
    char raiz[16];
    for (int i = 0; i < 8; i++) {
        snprintf(raiz, sizeof(raiz), "/mnt/usb%d", i);
        if (dentro(caminho, raiz)) return 1;
    }
    return dentro(caminho, "/mnt/ext0") || dentro(caminho, "/mnt/ext1");
}

static int nome_ok(const char *nome) {
    if (!nome[0] || strchr(nome, '/') || !strcmp(nome, ".") || !strcmp(nome, "..")) return 0;
    for (const char *p = nome; *p; p++) if ((unsigned char)*p < 0x20) return 0;
    return 1;
}

/* ------------------------------------------------------------ arquivos */

/* No PS4 devolve o proprio caminho; no teste, joga tudo para uma pasta temporaria */
static const char *real(const char *c, char *tmp, size_t max) {
#ifdef TESTE_LINUX
    snprintf(tmp, max, RAIZ_TESTE "%s", c);
    return tmp;
#else
    (void)tmp;
    (void)max;
    return c;
#endif
}

/* As funcoes "fs_" pegam T_SISTEMA so pelo tempo de abrir, renomear ou apagar */
static int fs_abrir(const char *c, int modo) {
    char t[800];
    travar(&T_SISTEMA);
    int fd = open(real(c, t, sizeof(t)), modo, 0666);
    soltar(&T_SISTEMA);
    return fd;
}

static int fs_apagar(const char *c) {
    char t[800];
    travar(&T_SISTEMA);
    int r = unlink(real(c, t, sizeof(t)));
    soltar(&T_SISTEMA);
    return r;
}

static int fs_renomear(const char *de, const char *para) {
    char a[800], b[800];
    travar(&T_SISTEMA);
    int r = rename(real(de, a, sizeof(a)), real(para, b, sizeof(b)));
    soltar(&T_SISTEMA);
    return r;
}

/* 0 = nao existe, 1 = arquivo, 2 = pasta ou algo que nao da para gravar */
static int fs_existe(const char *c, long long *tamanho) {
    int fd = fs_abrir(c, 0);
    if (fd < 0) return 0;
    long long t = (long long)lseek(fd, 0, 2);
    close(fd);
    if (tamanho) *tamanho = t < 0 ? 0 : t;
    fd = fs_abrir(c, F_ESCRITA);
    if (fd < 0) return 2;
    close(fd);
    return 1;
}

static void criar_pastas(const char *caminho) {
    char tmp[700], t[800];
    snprintf(tmp, sizeof(tmp), "%s", caminho);
    travar(&T_SISTEMA);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(real(tmp, t, sizeof(t)), 0777);
            *p = '/';
        }
    }
    mkdir(real(tmp, t, sizeof(t)), 0777);
    soltar(&T_SISTEMA);
}

static int escrever_fd(int fd, const unsigned char *dados, long len) {
    long feito = 0;
    while (feito < len) {
        ssize_t n = write(fd, dados + feito, (size_t)(len - feito));
        if (n <= 0) return 0;
        feito += (long)n;
    }
    return 1;
}

static int gravar_bloco(const char *caminho, long long deslocamento, const unsigned char *dados, long len) {
    int fd = fs_abrir(caminho, F_ESCRITA);
    if (fd < 0) return 0;
    int ok = 0;
    if (lseek(fd, (off_t)deslocamento, 0) >= 0) ok = escrever_fd(fd, dados, len);
    if (close(fd) != 0) ok = 0;
    return ok;
}

/* ------------------------------------------------------------ estado dos envios no HD (.part.info) */

typedef struct {
    char marca[8];
    long long tamanho;
    int bloco;
    int blocos;
    char fp[72];
} CabInfo;

static void preencher_cab(const Envio *e, CabInfo *c) {
    memset(c, 0, sizeof(*c));
    memcpy(c->marca, "FPS4I01", 8);
    c->tamanho = e->tamanho;
    c->bloco = BLOCO;
    c->blocos = e->blocos;
    snprintf(c->fp, sizeof(c->fp), "%s", e->fp);
}

/* Guarda no HD quais blocos ja chegaram. Chamar com T_OPER. */
static void salvar_info(Envio *e) {
    static unsigned char copia[MAX_BLOCOS / 8];
    static char tmp[720];
    CabInfo cab;
    travar(&T_ESTADO);
    if (!e->usado || e->cancelado || !e->sujo) {
        soltar(&T_ESTADO);
        return;
    }
    memcpy(copia, e->feito, sizeof(copia));
    preencher_cab(e, &cab);
    e->sujo = 0;
    e->salvo = agora();
    soltar(&T_ESTADO);

    /* primeiro garante que os blocos estao mesmo no disco, depois anota que chegaram */
    int ok = 0;
    int fd = fs_abrir(e->parcial, F_ESCRITA);
    if (fd >= 0) {
        ok = fsync(fd) == 0;
        close(fd);
    }
    if (ok) {
        snprintf(tmp, sizeof(tmp), "%s.t", e->info);
        fd = fs_abrir(tmp, F_ESCRITA | F_CRIAR | F_ZERAR);
        ok = fd >= 0;
        if (ok) {
            ok = escrever_fd(fd, (const unsigned char *)&cab, sizeof(cab)) && escrever_fd(fd, copia, sizeof(copia));
            if (fsync(fd) != 0) ok = 0;
            close(fd);
            if (ok) ok = fs_renomear(tmp, e->info) == 0;
            if (!ok) fs_apagar(tmp);
        }
    }
    if (!ok) {
        travar(&T_ESTADO);
        e->sujo = 1;
        soltar(&T_ESTADO);
    }
}

/* Le o .info e confere se e do mesmo arquivo. 1 = da para retomar */
static int carregar_info(Envio *e) {
    CabInfo cab, certo;
    if (fs_existe(e->parcial, 0) != 1) return 0;
    int fd = fs_abrir(e->info, 0);
    if (fd < 0) return 0;
    static unsigned char bits[MAX_BLOCOS / 8];
    size_t pos = 0;
    ssize_t n = read(fd, &cab, sizeof(cab));
    int ok = n == (ssize_t)sizeof(cab);
    while (ok && pos < sizeof(bits)) {
        n = read(fd, bits + pos, sizeof(bits) - pos);
        if (n <= 0) ok = 0;
        else pos += (size_t)n;
    }
    close(fd);
    if (!ok) return 0;
    preencher_cab(e, &certo);
    if (memcmp(&cab, &certo, sizeof(cab)) != 0) return 0;
    int soma = 0;
    memset(e->feito, 0, sizeof(e->feito));
    for (int i = 0; i < e->blocos; i++) {
        if (bits[i / 8] & (1 << (i % 8))) {
            e->feito[i / 8] |= (unsigned char)(1 << (i % 8));
            soma++;
        }
    }
    e->recebidos = soma;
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

/* chamar com T_ESTADO */
static Envio *achar_envio(const char *id) {
    for (int i = 0; i < MAX_ENVIOS; i++) {
        if (envios[i].usado && strcmp(envios[i].id, id) == 0) return &envios[i];
    }
    return 0;
}

/* Espera terminar de gravar o que estiver no meio. Chamar com T_OPER, sem T_ESTADO. */
static void esperar_blocos(Envio *e) {
    for (;;) {
        travar(&T_ESTADO);
        int n = e->emuso;
        soltar(&T_ESTADO);
        if (n <= 0) return;
        usleep(10000);
    }
}

static void liberar_envio(Envio *e) {
    travar(&T_ESTADO);
    e->cancelado = 1;
    soltar(&T_ESTADO);
    esperar_blocos(e);
    travar(&T_ESTADO);
    e->usado = 0;
    tela_mudou = 1;
    soltar(&T_ESTADO);
}

/* Existe outro celular mexendo nesse envio agora? Chamar com T_ESTADO. */
static int de_outro(const Envio *e, IP ip) {
    return e->dono != ip && (e->emuso > 0 || agora() - e->visto < 30);
}

/* ------------------------------------------------------------ listar pastas */

typedef struct {
    char *resp;
    size_t max;
    int pos;
    int indice;   /* quantos itens ja passaram */
    int desde;
    int cheio;
    int proximo;
    int primeiro;
} Lista;

static void lista_item(Lista *l, const char *nome, int dir) {
    int i = l->indice++;
    if (i < l->desde || l->cheio) return;
    if ((size_t)l->pos + 1700 > l->max) {
        l->cheio = 1;
        l->proximo = i;
        return;
    }
    l->pos += snprintf(l->resp + l->pos, l->max - (size_t)l->pos, "%s{\"n\":\"", l->primeiro ? "" : ",");
    l->pos += anexar_json(l->resp + l->pos, l->max - (size_t)l->pos, nome);
    l->pos += snprintf(l->resp + l->pos, l->max - (size_t)l->pos, "\",\"d\":%d}", dir ? 1 : 0);
    l->primeiro = 0;
}

#ifdef TESTE_LINUX
#include <dirent.h>
static int listar(const char *caminho, Lista *l) {
    char t[800];
    DIR *d = opendir(real(caminho, t, sizeof(t)));
    if (!d) return 0;
    struct dirent *de;
    while (!l->cheio && (de = readdir(d)) != 0) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        lista_item(l, de->d_name, de->d_type == DT_DIR);
    }
    closedir(d);
    return 1;
}
#else
/* funcao de listar pastas do PS4 (FreeBSD): nome real do simbolo na libkernel */
#ifdef __cplusplus
extern "C" {
#endif
int fp_getdents(int fd, char *buf, int nbytes) __asm__("getdents");
#ifdef __cplusplus
}
#endif

static char bloco_pasta[16384]; /* protegido por T_SISTEMA */

static int listar(const char *caminho, Lista *l) {
    travar(&T_SISTEMA);
    int fd = open(caminho, 0, 0);
    if (fd < 0) {
        soltar(&T_SISTEMA);
        return 0;
    }
    while (!l->cheio) {
        int lido = fp_getdents(fd, bloco_pasta, (int)sizeof(bloco_pasta));
        if (lido <= 0) break;
        int pos = 0;
        while (pos + 8 <= lido && !l->cheio) {
            /* struct dirent do FreeBSD: [0..3]=inode [4..5]=tamanho [6]=tipo [7]=tamanho do nome [8..]=nome */
            unsigned int inode = *(unsigned int *)(bloco_pasta + pos);
            unsigned int reclen = *(unsigned short *)(bloco_pasta + pos + 4);
            unsigned int tipo = *(unsigned char *)(bloco_pasta + pos + 6);
            unsigned int namlen = *(unsigned char *)(bloco_pasta + pos + 7);
            const char *nome = bloco_pasta + pos + 8;
            if (reclen == 0) break;
            int ponto = (namlen == 1 && nome[0] == '.') || (namlen == 2 && nome[0] == '.' && nome[1] == '.');
            if (inode != 0 && !ponto) {
                char limpo[256];
                memcpy(limpo, nome, namlen);
                limpo[namlen] = 0;
                lista_item(l, limpo, tipo == 4);
            }
            pos += (int)reclen;
        }
    }
    close(fd);
    soltar(&T_SISTEMA);
    return 1;
}
#endif

static int pasta_abre(const char *c) {
    int fd = fs_abrir(c, 0);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

/* Em "/", "/mnt" e "/user" mostra apenas o que pode ser usado. 1 = tratou */
static int listar_raizes(const char *caminho, Lista *l) {
    if (!strcmp(caminho, "/")) {
        lista_item(l, "data", 1);
        lista_item(l, "mnt", 1);
        if (pasta_abre("/user/data")) lista_item(l, "user", 1);
        return 1;
    }
    if (!strcmp(caminho, "/user")) {
        if (pasta_abre("/user/data")) lista_item(l, "data", 1);
        return 1;
    }
    if (!strcmp(caminho, "/mnt")) {
        char c[16];
        for (int i = 0; i < 10; i++) {
            if (i < 8) snprintf(c, sizeof(c), "/mnt/usb%d", i);
            else snprintf(c, sizeof(c), "/mnt/ext%d", i - 8);
            if (pasta_abre(c)) lista_item(l, c + 5, 1);
        }
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------ pareamento e sessoes */

static Sessao *sessao_de(Conexao *x) {
    char s[48];
    if (!cabecalho(x->req, "X-Session", s, sizeof(s))) return 0;
    Sessao *achou = 0;
    travar(&T_ESTADO);
    for (int i = 0; i < MAX_SESSOES; i++) {
        /* a chave so vale no aparelho que fez o pareamento */
        if (sessoes[i].usado && sessoes[i].ip == x->ip && iguais(sessoes[i].chave, s)) {
            sessoes[i].visto = agora();
            achou = &sessoes[i];
        }
    }
    soltar(&T_ESTADO);
    return achou;
}

/* chamar com T_ESTADO */
static Par *par_do_ip(IP ip, int criar) {
    Par *velho = 0;
    long t = agora();
    for (int i = 0; i < MAX_PARES; i++) {
        if (pares[i].usado && pares[i].ip == ip) return &pares[i];
    }
    if (!criar) return 0;
    for (int i = 0; i < MAX_PARES; i++) {
        Par *p = &pares[i];
        if (!p->usado) {
            velho = p;
            break;
        }
        /* nao esquece quem esta bloqueado nem quem esta digitando um codigo */
        if (p->bloqueado > t || (p->valido && p->expira > t)) continue;
        if (!velho || p->visto < velho->visto) velho = p;
    }
    if (!velho) return 0;
    memset(velho, 0, sizeof(*velho));
    velho->usado = 1;
    velho->ip = ip;
    return velho;
}

static void ip_texto(IP ip, char *s, size_t max) {
    snprintf(s, max, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

static void esperar_json(Conexao *x, long s) {
    char corpo[80];
    snprintf(corpo, sizeof(corpo), "{\"error\":\"espere\",\"left\":0,\"wait\":%ld}", s > 0 ? s : 1);
    enviar_json(x, 429, corpo);
}

static void rota_pair(Conexao *x) {
    char token[48];
    int r = json_texto(x->corpo, "token", token, sizeof(token));
    int viaqr = r != 0 && strcmp(token, "manual") != 0;
    char msg[200];
    msg[0] = 0;
    long t = agora(), esperar = 0;
    int estado = 200;

    travar(&T_ESTADO);
    if (viaqr && !iguais(token, token_qr)) {
        estado = 401;
    } else {
        Par *p = par_do_ip(x->ip, 1);
        if (!p) {
            esperar = 30;
        } else if (!viaqr && p->bloqueado > t) {
            esperar = p->bloqueado - t;
        } else if (!viaqr && manual_bloqueado > t) {
            esperar = manual_bloqueado - t;
        } else {
            p->visto = t;
            p->viaqr = viaqr;
            /* pedir de novo mostra o MESMO codigo; as tentativas ja usadas continuam contando */
            if (!p->valido || p->expira - t < 30) {
                unsigned int n;
                do sortear((unsigned char *)&n, 4); while (n >= 4294960000u);
                snprintf(p->codigo, sizeof(p->codigo), "%04u", n % 10000u);
                p->valido = 1;
                p->expira = t + 120;
                p->avisado = 0;
            }
            if (t - p->avisado >= 3) {
                p->avisado = t;
                snprintf(msg, sizeof(msg), "Fast PS4: código de pareamento %s (vale 2 minutos)", p->codigo);
            }
            tela_mudou = 1;
        }
    }
    soltar(&T_ESTADO);

    if (msg[0]) avisar(msg);
    if (estado == 401) erro_json(x, 401, "qr_antigo");
    else if (esperar) esperar_json(x, esperar);
    else enviar_json(x, 200, "{\"ok\":true}");
}

static void rota_confirm(Conexao *x) {
    char digitado[24], corpo[120], quem[24], msg[160];
    json_texto(x->corpo, "code", digitado, sizeof(digitado));
    corpo[0] = msg[0] = 0;
    long t = agora(), esperar = 0;
    int estado = 200;
    const char *erro = "";
    ip_texto(x->ip, quem, sizeof(quem));

    travar(&T_ESTADO);
    Par *p = par_do_ip(x->ip, 0);
    if (p && !p->viaqr && p->bloqueado > t) {
        esperar = p->bloqueado - t;
    } else if (!p || !p->valido) {
        estado = 410;
        erro = "sem_codigo";
    } else if (t > p->expira) {
        p->valido = 0;
        estado = 410;
        erro = "expirado";
    } else if (iguais(digitado, p->codigo)) {
        /* troca so a sessao deste mesmo celular; os outros continuam conectados */
        Sessao *s = 0, *velha = 0;
        for (int i = 0; i < MAX_SESSOES; i++) if (sessoes[i].usado && sessoes[i].ip == x->ip) s = &sessoes[i];
        for (int i = 0; i < MAX_SESSOES && !s; i++) if (!sessoes[i].usado) s = &sessoes[i];
        if (!s) {
            for (int i = 0; i < MAX_SESSOES; i++)
                if (t - sessoes[i].visto > 300 && (!velha || sessoes[i].visto < velha->visto)) velha = &sessoes[i];
            s = velha;
        }
        if (!s) {
            estado = 429;
            erro = "muitos_celulares";
        } else {
            s->usado = 1;
            s->ip = x->ip;
            s->visto = t;
            sortear_chave(s->chave);
            snprintf(corpo, sizeof(corpo), "{\"session\":\"%s\"}", s->chave);
            snprintf(msg, sizeof(msg), "Fast PS4: celular conectado (%s)", quem);
            if (p->viaqr) sortear_token(); /* cada QR serve para um pareamento */
            memset(p, 0, sizeof(*p));
        }
    } else {
        p->erros++;
        if (t - erros_desde > 600) {
            erros_desde = t;
            erros_gerais = 0;
        }
        if (!p->viaqr && ++erros_gerais >= 15) {
            erros_gerais = 0;
            manual_bloqueado = t + 600;
            snprintf(msg, sizeof(msg), "Fast PS4: muitos códigos errados na rede. Por 10 minutos, só conecta pelo QR code.");
        }
        int resta = 3 - p->erros;
        if (resta <= 0) {
            long tempo = 60L << (p->nivel > 4 ? 4 : p->nivel);
            if (tempo > 900) tempo = 900;
            p->nivel++;
            p->erros = 0;
            p->valido = 0;
            p->bloqueado = t + tempo;
            if (p->viaqr) sortear_token();
            snprintf(corpo, sizeof(corpo), "{\"left\":0,\"wait\":%ld}", tempo);
            if (!msg[0]) snprintf(msg, sizeof(msg), "Fast PS4: 3 códigos errados vindos de %s. Aparelho bloqueado por %ld min.", quem, tempo / 60);
        } else {
            snprintf(corpo, sizeof(corpo), "{\"left\":%d}", resta);
        }
        estado = 403;
    }
    tela_mudou = 1;
    soltar(&T_ESTADO);

    if (esperar) esperar_json(x, esperar);
    else if (corpo[0]) enviar_json(x, estado, corpo);
    else erro_json(x, estado, erro);
    if (msg[0]) avisar_tudo(msg);
}

static void rota_disconnect(Conexao *x, Sessao *s) {
    travar(&T_ESTADO);
    if (s->ip == x->ip) s->usado = 0;
    tela_mudou = 1;
    soltar(&T_ESTADO);
    enviar_json(x, 200, "{\"ok\":true}");
}

/* ------------------------------------------------------------ envio de arquivos */

/* Le e confere pasta, nome e tamanho. Monta o caminho do destino. */
static int ler_alvo(Conexao *x, char *dir, size_t mdir, char *nome, size_t mnome, long long *tam) {
    const char *j = x->corpo;
    int a = json_texto(j, "dir", dir, mdir);
    int b = json_texto(j, "name", nome, mnome);
    *tam = 0;
    json_numero(j, "size", tam);
    if (b < 0) {
        erro_json(x, 400, "nome_comprido");
        return 0;
    }
    if (a != 1 || b != 1 || *tam <= 0 || !normalizar(dir) || !nome_ok(nome)) {
        erro_json(x, 400, "caminho_invalido");
        return 0;
    }
    if (!permitido(dir)) {
        erro_json(x, 403, "pasta_protegida");
        return 0;
    }
    if ((*tam + BLOCO - 1) / BLOCO > MAX_BLOCOS) {
        erro_json(x, 400, "arquivo_grande");
        return 0;
    }
    return 1;
}

static void rota_upload_init(Conexao *x) {
    char dir[420], nome[240], fp[72], destino[700], msg[900], id[24];
    long long tam = 0, sobrescrever = 0, atual = 0;
    if (!ler_alvo(x, dir, sizeof(dir), nome, sizeof(nome), &tam)) return;
    json_texto(x->corpo, "fp", fp, sizeof(fp));
    json_numero(x->corpo, "overwrite", &sobrescrever);
    snprintf(destino, sizeof(destino), "%s/%s", dir, nome);
    gerar_id(dir, nome, tam, id);

    travar(&T_OPER);
    int existe = fs_existe(destino, &atual);
    if (existe == 2) {
        soltar(&T_OPER);
        erro_json(x, 409, "nome_ocupado");
        return;
    }
    if (existe == 1 && !sobrescrever) {
        soltar(&T_OPER);
        snprintf(msg, sizeof(msg), "{\"error\":\"existe\",\"size\":%lld}", atual);
        enviar_json(x, 409, msg);
        return;
    }

    /* outro envio para o mesmo destino? */
    Envio *e = 0;
    int ocupado = 0;
    for (int i = 0; i < MAX_ENVIOS; i++) {
        Envio *k = &envios[i];
        travar(&T_ESTADO);
        int mesmo = k->usado && strcmp(k->destino, destino) == 0;
        int trava = mesmo && de_outro(k, x->ip);
        int igual = mesmo && strcmp(k->id, id) == 0 && strcmp(k->fp, fp) == 0;
        soltar(&T_ESTADO);
        if (trava) ocupado = 1;
        else if (igual) e = k;
        else if (mesmo) liberar_envio(k); /* mesma pasta e nome, mas outro conteudo */
    }
    if (ocupado) {
        soltar(&T_OPER);
        erro_json(x, 409, "em_uso");
        return;
    }
    if (e && fs_existe(e->parcial, 0) != 1) { /* apagaram o .part por fora */
        liberar_envio(e);
        e = 0;
    }

    int retomando = e != 0;
    if (!e) {
        Envio *vaga = 0;
        travar(&T_ESTADO);
        for (int i = 0; i < MAX_ENVIOS && !vaga; i++) if (!envios[i].usado) vaga = &envios[i];
        if (!vaga) {
            /* todas ocupadas: guarda no HD o envio parado ha mais tempo e usa a vaga dele */
            for (int i = 0; i < MAX_ENVIOS; i++) {
                Envio *k = &envios[i];
                if (k->emuso == 0 && agora() - k->visto > 60 && (!vaga || k->visto < vaga->visto)) vaga = k;
            }
        }
        soltar(&T_ESTADO);
        if (vaga && vaga->usado) {
            salvar_info(vaga);
            if (vaga->sujo) vaga = 0; /* nao deu para guardar: nao joga fora */
            else liberar_envio(vaga);
        }
        if (!vaga) {
            soltar(&T_OPER);
            erro_json(x, 429, "muitos_envios");
            return;
        }
        e = vaga;
        travar(&T_ESTADO);
        memset(e, 0, sizeof(Envio)); /* usado = 0: ninguem mais enxerga esta vaga ainda */
        soltar(&T_ESTADO);
        snprintf(e->id, sizeof(e->id), "%s", id);
        snprintf(e->fp, sizeof(e->fp), "%s", fp);
        snprintf(e->nome, sizeof(e->nome), "%s", nome);
        snprintf(e->destino, sizeof(e->destino), "%s", destino);
        snprintf(e->parcial, sizeof(e->parcial), "%s.part", destino);
        snprintf(e->info, sizeof(e->info), "%s.part.info", destino);
        e->tamanho = tam;
        e->blocos = (int)((tam + BLOCO - 1) / BLOCO);
        retomando = carregar_info(e);
        if (!retomando) {
            criar_pastas(dir);
            fs_apagar(e->info);
            int fd = fs_abrir(e->parcial, F_ESCRITA | F_CRIAR | F_ZERAR);
            if (fd < 0) {
                soltar(&T_OPER);
                snprintf(msg, sizeof(msg), "Fast PS4: ERRO - não consegui criar o arquivo em %s", dir);
                avisar_tudo(msg);
                erro_json(x, 500, "nao_criou");
                return;
            }
            close(fd);
        }
    }
    travar(&T_ESTADO);
    if (!e->usado) e->sujo = !retomando;
    e->usado = 1;
    e->dono = x->ip;
    e->visto = agora();
    e->erro_avisado = 0;
    e->sobrescrever = sobrescrever != 0;
    int pos = snprintf(x->resp, TAM_RESP, "{\"id\":\"%s\",\"chunk\":%d,\"resumed\":%s,\"count\":%d,\"map\":\"",
                       e->id, BLOCO, retomando ? "true" : "false", e->recebidos);
    /* cada caractere hexadecimal diz quais de 4 blocos seguidos ja chegaram (bit 0 = o primeiro) */
    for (int i = 0; i < e->blocos; i += 4) {
        int v = (e->feito[i / 8] >> (i % 8)) & 15;
        x->resp[pos++] = "0123456789abcdef"[v];
    }
    snprintf(x->resp + pos, TAM_RESP - (size_t)pos, "\"}");
    tela_mudou = 1;
    soltar(&T_ESTADO);
    salvar_info(e);
    soltar(&T_OPER);
    snprintf(msg, sizeof(msg), retomando ? "Fast PS4: retomando %s" : "Fast PS4: recebendo %s", nome);
    avisar_tudo(msg);
    enviar_json(x, 200, x->resp);
}

/* Diz se ja existe um arquivo com esse nome, sem criar nada */
static void rota_upload_check(Conexao *x) {
    char dir[420], nome[240], destino[700], corpo[160];
    long long tam = 0, atual = 0;
    if (!ler_alvo(x, dir, sizeof(dir), nome, sizeof(nome), &tam)) return;
    snprintf(destino, sizeof(destino), "%s/%s", dir, nome);
    int existe = fs_existe(destino, &atual);
    snprintf(corpo, sizeof(corpo), "{\"exists\":%s,\"blocked\":%s,\"size\":%lld}", existe ? "true" : "false",
             existe == 2 ? "true" : "false", atual);
    enviar_json(x, 200, corpo);
}

static int pegar_buffer(void) {
    for (int volta = 0; volta < 6000; volta++) {
        travar(&T_ESTADO);
        for (int i = 0; i < total_buffers; i++) {
            if (buffer_livre[i]) {
                buffer_livre[i] = 0;
                soltar(&T_ESTADO);
                return i;
            }
        }
        soltar(&T_ESTADO);
        usleep(3000);
    }
    return -1;
}

static void devolver_buffer(int i) {
    travar(&T_ESTADO);
    buffer_livre[i] = 1;
    soltar(&T_ESTADO);
}

static void rota_upload_chunk(Conexao *x) {
    char id[24], idx[16];
    if (!parametro(x->caminho, "id", id, sizeof(id)) || !parametro(x->caminho, "i", idx, sizeof(idx))) {
        erro_json(x, 400, "parametros");
        return;
    }
    long long n = texto_para_ll(idx);
    long long esperado = 0;
    int estado = 200, repetido = 0;
    int corpo_len = x->na_mao + x->resta;

    travar(&T_ESTADO);
    Envio *e = achar_envio(id);
    if (!e) estado = 404;
    else if (e->cancelado) estado = 410;
    else if (e->dono != x->ip) estado = 403;
    else if (n < 0 || n >= e->blocos) estado = 400;
    else {
        esperado = e->tamanho - n * BLOCO;
        if (esperado > BLOCO) esperado = BLOCO;
        repetido = (e->feito[n / 8] >> (n % 8)) & 1;
        e->visto = agora();
    }
    soltar(&T_ESTADO);
    if (estado != 200) {
        erro_json(x, estado, estado == 404 ? "envio_desconhecido" : estado == 410 ? "cancelado"
                             : estado == 403 ? "em_uso" : "parametros");
        return;
    }
    if (corpo_len != (int)esperado) {
        erro_json(x, 400, "tamanho_do_bloco");
        return;
    }
    if (repetido) { /* a resposta anterior se perdeu no caminho */
        if (ler_corpo(x, 0, 90)) enviar_json(x, 200, "{\"ok\":true}");
        return;
    }

    int b = pegar_buffer();
    if (b < 0) {
        erro_json(x, 503, "ocupado");
        return;
    }
    /* a rede enche varios buffers ao mesmo tempo; so a gravacao no HD vai um por vez */
    if (!ler_corpo(x, buffers[b], 90)) {
        devolver_buffer(b);
        x->resta = 0;
        return;
    }
    char parcial[700];
    travar(&T_ESTADO);
    e = achar_envio(id);
    int vale = e && !e->cancelado;
    if (vale) {
        e->emuso++; /* daqui em diante ninguem apaga nem reaproveita este envio */
        snprintf(parcial, sizeof(parcial), "%s", e->parcial);
    }
    soltar(&T_ESTADO);
    if (!vale) {
        devolver_buffer(b);
        erro_json(x, 410, "cancelado");
        return;
    }

    travar(&T_DISCO);
    int ok = gravar_bloco(parcial, n * BLOCO, buffers[b], (long)esperado);
    soltar(&T_DISCO);
    devolver_buffer(b);

    int avisar_erro = 0;
    travar(&T_ESTADO);
    if (ok) {
        if (!((e->feito[n / 8] >> (n % 8)) & 1)) {
            e->feito[n / 8] |= (unsigned char)(1 << (n % 8));
            e->recebidos++;
            e->sujo = 1;
        }
    } else if (!e->erro_avisado && !e->cancelado) {
        e->erro_avisado = 1;
        avisar_erro = 1;
    }
    e->visto = agora();
    e->emuso--;
    soltar(&T_ESTADO);

    if (avisar_erro) {
        char msg[800];
        snprintf(msg, sizeof(msg), "Fast PS4: ERRO ao gravar em %s. Confira o espaço livre.", parcial);
        avisar_tudo(msg);
    }
    if (ok) enviar_json(x, 200, "{\"ok\":true}");
    else erro_json(x, 500, "falha_ao_gravar");
}

static void rota_upload_finish(Conexao *x) {
    char id[24], msg[900];
    json_texto(x->corpo, "id", id, sizeof(id));
    travar(&T_OPER);
    travar(&T_ESTADO);
    Envio *e = achar_envio(id);
    int estado = 200;
    const char *erro = "";
    if (!e) {
        estado = 404;
        erro = "envio_desconhecido";
        for (int i = 0; i < 4 && id[0]; i++) if (!strcmp(concluidos[i], id)) estado = 0;
    } else if (e->dono != x->ip) {
        estado = 403;
        erro = "em_uso";
    } else if (e->recebidos < e->blocos) {
        estado = 400;
        erro = "faltam_blocos";
    }
    soltar(&T_ESTADO);
    if (estado == 0) { /* ja tinha terminado; a resposta e que nao chegou */
        soltar(&T_OPER);
        enviar_json(x, 200, "{\"ok\":true}");
        return;
    }
    if (estado == 200) {
        esperar_blocos(e);
        /* apareceu um arquivo com esse nome depois que o envio comecou? */
        int existe = fs_existe(e->destino, 0);
        if (existe == 2 || (existe == 1 && !e->sobrescrever)) {
            estado = 409;
            erro = existe == 2 ? "nome_ocupado" : "existe";
        } else {
            int fd = fs_abrir(e->parcial, F_ESCRITA);
            int ok = 0;
            if (fd >= 0) {
                ok = fsync(fd) == 0;
                close(fd);
            }
            if (!ok || fs_renomear(e->parcial, e->destino) != 0) {
                estado = 500;
                erro = "falha_ao_finalizar";
            } else {
                fs_apagar(e->info);
            }
        }
    }
    if (estado != 200) {
        soltar(&T_OPER);
        if (estado == 500) avisar_tudo("Fast PS4: ERRO ao finalizar o arquivo");
        erro_json(x, estado, erro);
        return;
    }
    snprintf(msg, sizeof(msg), "Fast PS4: arquivo salvo em %s", e->destino);
    travar(&T_ESTADO);
    snprintf(concluidos[concluido_pos], sizeof(concluidos[0]), "%s", id);
    concluido_pos = (concluido_pos + 1) % 4;
    e->usado = 0;
    soltar(&T_ESTADO);
    soltar(&T_OPER);
    avisar_tudo(msg);
    enviar_json(x, 200, "{\"ok\":true}");
}

/* Para o envio e apaga o .part, liberando o espaco. Funciona ate depois de reabrir o Fast PS4. */
static void rota_upload_cancel(Conexao *x) {
    char dir[420], nome[240], id[24], destino[700], parcial[720], info[720], msg[400];
    long long tam = 0;
    if (!ler_alvo(x, dir, sizeof(dir), nome, sizeof(nome), &tam)) return;
    gerar_id(dir, nome, tam, id);
    snprintf(destino, sizeof(destino), "%s/%s", dir, nome);
    snprintf(parcial, sizeof(parcial), "%s.part", destino);
    snprintf(info, sizeof(info), "%s.part.info", destino);

    travar(&T_OPER);
    int ocupado = 0, conhecido = 0;
    for (int i = 0; i < MAX_ENVIOS; i++) {
        travar(&T_ESTADO);
        int mesmo = envios[i].usado && !strcmp(envios[i].destino, destino);
        int igual = mesmo && !strcmp(envios[i].id, id);
        int outro = mesmo && (de_outro(&envios[i], x->ip) || !igual);
        soltar(&T_ESTADO);
        if (outro) ocupado = 1;
        else if (igual) {
            liberar_envio(&envios[i]);
            conhecido = 1;
        }
    }
    if (ocupado) {
        soltar(&T_OPER);
        erro_json(x, 409, "em_uso");
        return;
    }
    /* so apaga .part que foi criado pelo Fast PS4 */
    int apagou = 1;
    if (conhecido || fs_existe(info, 0) == 1) {
        if (fs_existe(parcial, 0) == 1) apagou = fs_apagar(parcial) == 0;
        if (apagou) fs_apagar(info);
        conhecido = 1;
    }
    soltar(&T_OPER);
    if (!apagou) {
        erro_json(x, 500, "nao_apagou");
        return;
    }
    if (conhecido) {
        snprintf(msg, sizeof(msg), "Fast PS4: envio cancelado e espaço liberado (%s)", nome);
        avisar_tudo(msg);
    }
    enviar_json(x, 200, conhecido ? "{\"ok\":true,\"deleted\":true}" : "{\"ok\":true,\"deleted\":false}");
}

/* ------------------------------------------------------------ pastas */

static void rota_list(Conexao *x) {
    char caminho[520];
    long long desde = 0;
    if (json_texto(x->corpo, "path", caminho, sizeof(caminho)) != 1 || !normalizar(caminho)) {
        erro_json(x, 400, "caminho_invalido");
        return;
    }
    json_numero(x->corpo, "from", &desde);
    if (desde < 0 || desde > 10000000) desde = 0;
    Lista l;
    memset(&l, 0, sizeof(l));
    l.resp = x->resp;
    l.max = TAM_RESP;
    l.desde = (int)desde;
    l.primeiro = 1;
    l.pos = snprintf(l.resp, l.max, "{\"path\":\"");
    l.pos += anexar_json(l.resp + l.pos, l.max - (size_t)l.pos, caminho);
    l.pos += snprintf(l.resp + l.pos, l.max - (size_t)l.pos, "\",\"entries\":[");
    if (!listar_raizes(caminho, &l)) {
        if (!permitido(caminho)) {
            erro_json(x, 403, "pasta_protegida");
            return;
        }
        if (!listar(caminho, &l)) {
            erro_json(x, 404, "nao_abriu");
            return;
        }
    }
    /* "next" diz de onde pedir o resto; 0 = acabou */
    snprintf(l.resp + l.pos, l.max - (size_t)l.pos, "],\"next\":%d,\"truncated\":%s}", l.proximo,
             l.cheio ? "true" : "false");
    enviar_json(x, 200, x->resp);
}

static void rota_mkdir(Conexao *x) {
    char caminho[420];
    if (json_texto(x->corpo, "path", caminho, sizeof(caminho)) != 1 || !normalizar(caminho)) {
        erro_json(x, 400, "caminho_invalido");
        return;
    }
    if (!permitido(caminho)) {
        erro_json(x, 403, "pasta_protegida");
        return;
    }
    criar_pastas(caminho);
    if (!pasta_abre(caminho)) {
        erro_json(x, 500, "nao_criou");
        return;
    }
    enviar_json(x, 200, "{\"ok\":true}");
}

/* ------------------------------------------------------------ instalacao em segundo plano (BGFT) */

#ifndef TESTE_LINUX
typedef struct {
    void *heap;
    size_t heapSize;
} BgftInit;

typedef struct {
    int userId;
    int entitlementType;
    const char *id;
    const char *contentUrl;
    const char *contentExUrl;
    const char *contentName;
    const char *iconPath;
    const char *skuId;
    int option;
    const char *playgoScenarioId;
    const char *releaseDate;
    const char *packageType;
    const char *packageSubType;
    unsigned long long packageSize;
} BgftParam;

static unsigned char bgft_heap[1024 * 1024] __attribute__((aligned(16384)));
static int bgft_pronto = 0;

static int (*fn_user_init)(void *);
static int (*fn_user_fg)(int *);
static int (*fn_appinst_init)(void);
static int (*fn_bgft_init)(BgftInit *);
static int (*fn_bgft_reg)(BgftParam *, int *);
static int (*fn_bgft_reg_debug)(BgftParam *, int *);
static int (*fn_bgft_start)(int);

static int simbolo(int modulo, const char *nome, void *destino) {
    void *p = 0;
    if (sceKernelDlsym(modulo, nome, &p) != 0 || !p) return 0;
    *(void **)destino = p;
    return 1;
}

static int modulo(const char *caminho) {
    return sceKernelLoadStartModule(caminho, 0, 0, 0, 0, 0);
}

/* Carrega os modulos do sistema (uma vez). Devolve 0 se deu certo; senao, o codigo e a etapa. */
static int preparar_bgft(const char **etapa) {
    if (bgft_pronto) return 0;

    *etapa = "carregar modulos do sistema";
    int user = modulo("/system/common/lib/libSceUserService.sprx");
    if (user < 0) return user;
    int appinst = modulo("/system/common/lib/libSceAppInstUtil.sprx");
    if (appinst < 0) return appinst;
    int bgft = modulo("/system/common/lib/libSceBgft.sprx");
    if (bgft < 0) return bgft;

    *etapa = "localizar funcoes do sistema";
    if (!simbolo(user, "sceUserServiceInitialize", &fn_user_init) ||
        !simbolo(user, "sceUserServiceGetForegroundUser", &fn_user_fg) ||
        !simbolo(appinst, "sceAppInstUtilInitialize", &fn_appinst_init) ||
        !simbolo(bgft, "sceBgftServiceIntInit", &fn_bgft_init) ||
        !simbolo(bgft, "sceBgftServiceIntDebugDownloadRegisterPkg", &fn_bgft_reg_debug) ||
        !simbolo(bgft, "sceBgftServiceIntDownloadStartTask", &fn_bgft_start))
        return -1;
    if (!simbolo(bgft, "sceBgftServiceDownloadRegisterTask", &fn_bgft_reg) &&
        !simbolo(bgft, "sceBgftServiceIntDownloadRegisterTask", &fn_bgft_reg))
        return -1;

    int prioridade = 700;
    fn_user_init(&prioridade); /* erro de "ja iniciado" pode ser ignorado */

    *etapa = "iniciar o instalador";
    int r = fn_appinst_init();
    if (r != 0) return r;

    *etapa = "iniciar a fila de downloads";
    BgftInit ini;
    ini.heap = bgft_heap;
    ini.heapSize = sizeof(bgft_heap);
    r = fn_bgft_init(&ini);
    if (r != 0 && (unsigned int)r != 0x80990001u) return r;

    bgft_pronto = 1;
    return 0;
}

static int registrar_download(const char *url, const char *nome, const char *content_id, const char *tipo,
                              long long tamanho, int patch, int *tarefa, const char **etapa) {
    int r = preparar_bgft(etapa);
    if (r != 0) return r;

    *etapa = "identificar o usuario";
    int usuario = 0;
    r = fn_user_fg(&usuario);
    if (r != 0) return r;

    BgftParam p;
    memset(&p, 0, sizeof(p));
    p.userId = usuario;
    p.entitlementType = 5;
    p.id = content_id;
    p.contentUrl = url;
    p.contentName = nome;
    p.iconPath = "";
    p.playgoScenarioId = "0";
    p.option = 0x10000; /* nao acrescentar parametros de CDN no link */
    p.packageType = tipo;
    p.packageSubType = "";
    p.packageSize = (unsigned long long)tamanho;

    *etapa = "registrar o download";
    int id = -1;
    r = -1;
    if (!patch) r = fn_bgft_reg(&p, &id);
    /* "ja instalado" nao adianta tentar de novo */
    if ((patch || r != 0 || id < 0) && (unsigned int)r != 0x80990088u) {
        id = -1;
        r = fn_bgft_reg_debug(&p, &id);
    }
    if (r != 0) return r;
    if (id < 0) return -1;

    *etapa = "iniciar o download";
    r = fn_bgft_start(id);
    if (r != 0) return r;
    *tarefa = id;
    return 0;
}

static int instalar(const char *url, const char *nome, const char *content_id, const char *tipo,
                    long long tamanho, int patch, int *tarefa, const char **etapa) {
    CredencialSalva antes;
    memset(&antes, 0, sizeof(antes));
    *etapa = "pedir permissao ao GoldHEN";
    int r = goldhen(GOLDHEN_JAILBREAK, &antes);
    if (r != 0) return r;
    r = registrar_download(url, nome, content_id, tipo, tamanho, patch, tarefa, etapa);
    goldhen(GOLDHEN_UNJAILBREAK, &antes);
    return r;
}
#else
static int instalar(const char *url, const char *nome, const char *content_id, const char *tipo,
                    long long tamanho, int patch, int *tarefa, const char **etapa) {
    printf("[BGFT] %s | %s | %s | %s | %lld | patch=%d\n", url, nome, content_id, tipo, tamanho, patch);
    *etapa = "";
    *tarefa = 1;
    return 0;
}
#endif

/* ------------------------------------------------------------ espaço livre */

#ifdef TESTE_LINUX
#include <sys/statfs.h>
static int espaco_livre(long long *livre, long long *total) {
    struct statfs s;
    if (statfs("/tmp", &s) != 0) return 0;
    *livre = (long long)s.f_bavail * (long long)s.f_bsize;
    *total = (long long)s.f_blocks * (long long)s.f_bsize;
    return 1;
}
#else
#if USAR_STATFS
/* _fstatfs da libkernel: espaco do disco onde esta a pasta aberta */
#ifdef __cplusplus
extern "C" {
#endif
int fp_fstatfs(int fd, void *dados) __asm__("_fstatfs");
#ifdef __cplusplus
}
#endif
#endif
static unsigned char dados_statfs[4096];

static int espaco_livre(long long *livre, long long *total) {
#if USAR_STATFS
    CredencialSalva antes;
    memset(&antes, 0, sizeof(antes));
    int j = goldhen(GOLDHEN_JAILBREAK, &antes);
    memset(dados_statfs, 0, sizeof(dados_statfs));
    int fd = open("/user", 0, 0);
    if (fd < 0) fd = open("/data", 0, 0);
    int r = fd < 0 ? -1 : fp_fstatfs(fd, dados_statfs);
    if (fd >= 0) close(fd);
    if (j == 0) goldhen(GOLDHEN_UNJAILBREAK, &antes);
    if (r != 0) return 0;
    /* struct statfs do FreeBSD 9: [16]=tamanho do bloco [32]=blocos [40]=livres [48]=livres p/ usuario */
    unsigned long long bsize = *(unsigned long long *)(dados_statfs + 16);
    unsigned long long blocos = *(unsigned long long *)(dados_statfs + 32);
    long long avail = *(long long *)(dados_statfs + 48);
    if (bsize < 512 || bsize > (1ULL << 24) || blocos == 0 || avail < 0) return 0;
    unsigned long long tot = blocos * bsize;
    unsigned long long liv = (unsigned long long)avail * bsize;
    /* se os numeros nao parecem de um disco de PS4, nao informa nada */
    if (tot < (20ULL << 30) || tot > (20ULL << 40) || liv > tot) return 0;
    *livre = (long long)liv;
    *total = (long long)tot;
    return 1;
#else
    (void)livre;
    (void)total;
    return 0;
#endif
}
#endif


static void rota_space(Conexao *x) {
    long long livre = 0, total = 0;
    travar(&T_SISTEMA);
    int ok = espaco_livre(&livre, &total);
    soltar(&T_SISTEMA);
    if (!ok) {
        enviar_json(x, 200, "{\"ok\":false}");
        return;
    }
    char corpo[128];
    snprintf(corpo, sizeof(corpo), "{\"ok\":true,\"free\":%lld,\"total\":%lld}", livre, total);
    enviar_json(x, 200, corpo);
}

static void rota_install(Conexao *x) {
    char url[2048], nome[600], content_id[48], tipo[16];
    long long tamanho = 0, patch = 0;
    const char *json = x->corpo;
    json_texto(json, "url", url, sizeof(url));
    json_texto(json, "name", nome, sizeof(nome));
    json_texto(json, "contentId", content_id, sizeof(content_id));
    json_texto(json, "type", tipo, sizeof(tipo));
    json_numero(json, "size", &tamanho);
    json_numero(json, "patch", &patch);

    if ((!igual_prefixo(url, "http://") && !igual_prefixo(url, "https://")) || strlen(content_id) != 36 ||
        strncmp(tipo, "PS4", 3) != 0 || tamanho <= 0) {
        enviar_json(x, 200, "{\"ok\":false,\"error\":\"ler os dados - atualize o app do celular\"}");
        return;
    }

    int tarefa = -1;
    const char *etapa = "";
    travar(&T_SISTEMA);
    int r = instalar(url, nome, content_id, tipo, tamanho, patch != 0, &tarefa, &etapa);
    soltar(&T_SISTEMA);
    char corpo[200];
    if (r == 0) {
        snprintf(corpo, sizeof(corpo), "{\"ok\":true,\"task\":%d}", tarefa);
        avisar_tudo("Fast PS4: download adicionado em Notificações > Downloads. Pode fechar o app.");
    } else {
        snprintf(corpo, sizeof(corpo), "{\"ok\":false,\"error\":\"%s\",\"code\":\"0x%08X\"}", etapa, (unsigned int)r);
        char msg[200];
        snprintf(msg, sizeof(msg), "Fast PS4: ERRO ao %s (0x%08X)", etapa, (unsigned int)r);
        avisar_tudo(msg);
    }
    enviar_json(x, 200, corpo);
}

/* ------------------------------------------------------------ QR code (versao 4, correcao L, ate 78 bytes) */

#define QR_LADO 33
static unsigned char qr[QR_LADO][QR_LADO];

static unsigned char gf_mul(unsigned char a, unsigned char b) {
    unsigned int r = 0, x = a;
    for (int i = 0; i < 8; i++) {
        if (b & (1 << i)) r ^= x << i;
    }
    for (int i = 14; i >= 8; i--) if (r & (1u << i)) r ^= 0x11du << (i - 8);
    return (unsigned char)r;
}

static int qr_fixo(int l, int c) {
    if (l == 6 || c == 6) return 1;
    if (l < 9 && c < 9) return 1;
    if (l < 9 && c >= QR_LADO - 8) return 1;
    if (l >= QR_LADO - 8 && c < 9) return 1;
    return l >= 24 && l <= 28 && c >= 24 && c <= 28;
}

static int qr_mascara(int m, int l, int c) {
    switch (m) {
        case 0: return (l + c) % 2 == 0;
        case 1: return l % 2 == 0;
        case 2: return c % 3 == 0;
        case 3: return (l + c) % 3 == 0;
        case 4: return (l / 2 + c / 3) % 2 == 0;
        case 5: return (l * c) % 2 + (l * c) % 3 == 0;
        case 6: return ((l * c) % 2 + (l * c) % 3) % 2 == 0;
        default: return ((l + c) % 2 + (l * c) % 3) % 2 == 0;
    }
}

static void qr_montar(const unsigned char *dados, int m) {
    memset(qr, 0, sizeof(qr));
    for (int i = 0; i < QR_LADO; i++) qr[6][i] = qr[i][6] = (unsigned char)(i % 2 == 0);
    static const int cantos[3][2] = {{0, 0}, {0, QR_LADO - 7}, {QR_LADO - 7, 0}};
    for (int k = 0; k < 3; k++) {
        for (int l = -1; l < 8; l++) for (int c = -1; c < 8; c++) {
            int y = cantos[k][0] + l, z = cantos[k][1] + c;
            if (y < 0 || z < 0 || y >= QR_LADO || z >= QR_LADO) continue;
            int d = l < 3 ? 3 - l : l - 3, e = c < 3 ? 3 - c : c - 3;
            if (e > d) d = e;
            qr[y][z] = (unsigned char)(d != 2 && d != 4);
        }
    }
    for (int l = -2; l <= 2; l++) for (int c = -2; c <= 2; c++)
        qr[26 + l][26 + c] = (unsigned char)(l == -2 || l == 2 || c == -2 || c == 2 || (l == 0 && c == 0));
    /* formato: correcao L (01) + mascara, com BCH */
    unsigned int f = (8u | (unsigned int)m) << 10, r = f;
    for (int i = 14; i >= 10; i--) if (r & (1u << i)) r ^= 0x537u << (i - 10);
    f = (f | r) ^ 0x5412u;
    for (int i = 0; i < 15; i++) {
        unsigned char b = (unsigned char)((f >> i) & 1);
        if (i < 6) qr[i][8] = b;
        else if (i < 8) qr[i + 1][8] = b;
        else if (i == 8) qr[8][7] = b;
        else qr[8][14 - i] = b;
        if (i < 8) qr[8][QR_LADO - 1 - i] = b;
        else qr[QR_LADO - 15 + i][8] = b;
    }
    qr[QR_LADO - 8][8] = 1;
    int bit = 0, sobe = 1;
    for (int c = QR_LADO - 1; c > 0; c -= 2) {
        if (c == 6) c--;
        for (int k = 0; k < QR_LADO; k++) {
            int l = sobe ? QR_LADO - 1 - k : k;
            for (int z = 0; z < 2; z++) {
                int cc = c - z;
                if (qr_fixo(l, cc)) continue;
                int v = bit < 800 ? (dados[bit / 8] >> (7 - bit % 8)) & 1 : 0;
                bit++;
                qr[l][cc] = (unsigned char)(v ^ qr_mascara(m, l, cc));
            }
        }
        sobe = !sobe;
    }
}

static int qr_nota(void) {
    int nota = 0;
    for (int d = 0; d < 2; d++) for (int l = 0; l < QR_LADO; l++) {
        int seq = 1;
        for (int c = 1; c < QR_LADO; c++) {
            int a = d ? qr[c][l] : qr[l][c], b = d ? qr[c - 1][l] : qr[l][c - 1];
            if (a == b) {
                seq++;
                if (seq == 5) nota += 3;
                else if (seq > 5) nota++;
            } else seq = 1;
        }
    }
    for (int l = 1; l < QR_LADO; l++) for (int c = 1; c < QR_LADO; c++)
        if (qr[l][c] == qr[l-1][c] && qr[l][c] == qr[l][c-1] && qr[l][c] == qr[l-1][c-1]) nota += 3;
    return nota;
}

static int qr_gerar(const char *texto) {
    int n = (int)strlen(texto);
    if (n > 78) return 0;
    unsigned char d[100];
    memset(d, 0, sizeof(d));
    d[0] = (unsigned char)(0x40 | (n >> 4));
    d[1] = (unsigned char)((n & 15) << 4);
    for (int i = 0; i < n; i++) {
        d[1 + i] |= (unsigned char)((unsigned char)texto[i] >> 4);
        d[2 + i] = (unsigned char)((unsigned char)texto[i] << 4);
    }
    for (int i = n + 2, k = 0; i < 80; i++, k++) d[i] = k % 2 ? 0x11 : 0xec;
    unsigned char g[21];
    memset(g, 0, sizeof(g));
    g[0] = 1;
    unsigned char raiz = 1;
    for (int i = 0; i < 20; i++) {
        for (int k = i + 1; k > 0; k--) g[k] = (unsigned char)(g[k] ^ gf_mul(g[k - 1], raiz));
        raiz = gf_mul(raiz, 2);
    }
    unsigned char r[100];
    memcpy(r, d, 100);
    for (int i = 0; i < 80; i++) {
        unsigned char f = r[i];
        for (int k = 0; k <= 20; k++) r[i + k] = (unsigned char)(r[i + k] ^ gf_mul(g[k], f));
    }
    memcpy(d + 80, r + 80, 20);
    int melhor = 0, menor = 1 << 30;
    for (int m = 0; m < 8; m++) {
        qr_montar(d, m);
        int nota = qr_nota();
        if (nota < menor) {
            menor = nota;
            melhor = m;
        }
    }
    qr_montar(d, melhor);
    return 1;
}

/* ------------------------------------------------------------ tela do PS4 */

#if defined(COM_TELA) || defined(TESTE_LINUX)

#define TELA_L 1920
#define TELA_A 1080

typedef struct { int cp, l, a, x, y, avanco, pos; } Glifo;
typedef struct {
    const Glifo *g;
    int n;
    const char *rle;
    unsigned char *px;
    int total;
    int altura;
} Fonte;

/* letras Inter (licenca OFL), ja desenhadas e compactadas */
static const Glifo G_PEQ[] = {
    {32,0,0,0,30,8,0}, {33,9,22,0,8,9,0}, {34,15,22,0,8,15,198}, {35,19,22,0,8,19,528}, {36,19,28,0,5,19,946}, {37,30,23,0,8,30,1478},
    {38,20,22,0,8,20,2168}, {39,9,22,0,8,9,2608}, {40,11,28,0,6,11,2806}, {41,11,28,0,6,11,3114}, {42,16,22,0,8,16,3422}, {43,20,16,0,14,20,3774},
    {44,9,9,0,27,9,4094}, {45,14,11,0,19,14,4175}, {46,9,5,0,25,9,4329}, {47,11,27,0,7,11,4374}, {48,19,22,0,8,19,4671}, {49,12,22,0,8,12,5089},
    {50,18,22,0,8,18,5353}, {51,19,22,0,8,19,5749}, {52,20,22,0,8,20,6167}, {53,19,22,0,8,19,6607}, {54,19,22,0,8,19,7025}, {55,17,22,0,8,17,7443},
    {56,19,22,0,8,19,7817}, {57,19,23,0,7,19,8235}, {58,9,16,0,14,9,8672}, {59,9,22,0,14,9,8816}, {60,20,17,0,13,20,9014}, {61,20,13,0,17,20,9354},
    {62,20,17,0,13,20,9614}, {63,16,22,0,8,16,9954}, {64,29,28,0,8,29,10306}, {65,21,22,0,8,21,11118}, {66,20,22,0,8,20,11580}, {67,22,22,0,8,22,12020},
    {68,22,22,0,8,22,12504}, {69,18,22,0,8,18,12988}, {70,18,22,0,8,18,13384}, {71,22,22,0,8,22,13780}, {72,22,22,0,8,22,14264}, {73,8,22,0,8,8,14748},
    {74,17,22,0,8,17,14924}, {75,21,22,0,8,21,15298}, {76,17,22,0,8,17,15760}, {77,27,22,0,8,27,16134}, {78,23,22,0,8,23,16728}, {79,23,22,0,8,23,17234},
    {80,19,22,0,8,19,17740}, {81,23,24,0,8,23,18158}, {82,19,22,0,8,19,18710}, {83,19,22,0,8,19,19128}, {84,20,22,0,8,20,19546}, {85,22,22,0,8,22,19986},
    {86,21,22,0,8,21,20470}, {87,30,22,0,8,30,20932}, {88,21,22,0,8,21,21592}, {89,21,22,0,8,21,22054}, {90,19,22,0,8,19,22516}, {91,11,27,0,7,11,22934},
    {92,11,27,0,7,11,23231}, {93,11,27,0,7,11,23528}, {94,14,21,0,9,14,23825}, {95,14,3,0,30,14,24119}, {96,10,23,0,7,10,24161}, {97,17,18,0,13,17,24391},
    {98,19,22,0,8,19,24697}, {99,17,17,0,13,17,25115}, {100,19,22,0,8,19,25404}, {101,18,17,0,13,18,25822}, {102,11,24,0,6,11,26128}, {103,19,24,0,13,19,26392},
    {104,18,22,0,8,18,26848}, {105,8,23,0,7,8,27244}, {106,9,30,-1,6,8,27428}, {107,17,22,0,8,17,27698}, {108,8,22,0,8,8,28072}, {109,27,17,0,13,27,28248},
    {110,18,17,0,13,18,28707}, {111,18,17,0,13,18,29013}, {112,19,23,0,13,19,29319}, {113,19,23,0,13,19,29756}, {114,12,17,0,13,12,30193}, {115,16,17,0,13,16,30397},
    {116,10,21,0,9,10,30669}, {117,18,17,0,13,18,30879}, {118,17,17,0,13,17,31185}, {119,25,17,0,13,25,31474}, {120,17,17,0,13,17,31899}, {121,17,23,0,13,17,32188},
    {122,17,17,0,13,17,32579}, {123,13,27,0,7,13,32868}, {124,10,36,0,1,10,33219}, {125,13,27,0,7,13,33579}, {126,20,12,0,18,20,33930}, {193,21,29,0,1,21,34170},
    {194,21,29,0,1,21,34779}, {195,21,29,0,1,21,35388}, {192,21,29,0,1,21,35997}, {199,22,28,0,8,22,36606}, {201,18,29,0,1,18,37222}, {202,18,29,0,1,18,37744},
    {205,9,29,0,1,8,38266}, {211,23,29,0,1,23,38527}, {212,23,29,0,1,23,39194}, {213,23,28,0,2,23,39861}, {218,22,29,0,1,22,40505}, {225,17,25,0,6,17,41143},
    {226,17,25,0,6,17,41568}, {227,17,24,0,7,17,41993}, {224,17,25,0,6,17,42401}, {231,17,23,0,13,17,42826}, {233,18,24,0,6,18,43217}, {234,18,24,0,6,18,43649},
    {237,8,24,0,6,8,44081}, {243,18,24,0,6,18,44273}, {244,18,24,0,6,18,44705}, {245,18,23,0,7,18,45137}, {250,18,24,0,6,18,45551}, {186,14,22,0,8,14,45983},
    {183,9,13,0,17,9,46291},
};
static const char D_PEQ[] =
    "a2dp3fa4dp3ea4dp3ea4dp3ea4cp3ea4cp3ea4cp3da4cp3da4bp3da4bp3da4bp3ca4bp3ca4bp3ca5p3ca5m3ba23bdba5copoda4ip3ka4h"
    "p3ja4bkolca2a3op2faip2la6op2eahp2la6np2dagp2ka6mp2dagp2ja6mp2cafp2ja6lp2baep2ia6kp2baep2ia6kp2a2dp2ha6fj2a2bj2"
    "ea198a6npla4dp2ga8p2ja4fp2ea7dp2ga4hp2ba7fp2ea4kpoa8hp2ba4mpma8kpoa5p2ja5op15jacp16hacj2kp2lj4mp2j3da4fp2ea4kp"
    "oa8hp2ca4mpma8kpoa5opja8mpla4cp2ha4cj3p2nj4kp2lj2dafp16eahp16ba4hp2ca4mpma8jpoa5opja8mpma4cp2ha8opja4ep2ea7cp2"
    "ha4hp2ca7ep2fa4jp2a6a8cmia16cpja16cpja13bgkop2mjfa9fop8mda6gp6op4oca4cop2necpjbhop2ma4ip2obacpja2ep3da3lp2ja2c"
    "pja3mn2ga3mp2ja2cpja10jp2odacpja10dp3ojepja11hp6mea11fop6ojca10fkop6ia11cpn2p4ia10cpjadmp3ea9cpja2bnp2ka2ce3a3"
    "cpja3ip2ma2ep3ca2cpja3kp2ka2bp3ka2cpja2dp3ha3jp3kdcpjbhop2oca3bmp12fa5bkp9nfa8dilop2mjga13cpja16cpja16cmha8a5h"
    "momjba9fp2fa10lp5nba7copja10gp2jdhp2ia7lpnba10kpoa3lpna6gp2ea11npka3ip2a5copja12npka3ip2a5lpnba12lpna3lpna4hp2"
    "da13hp2gbeopja3cp2ia14bnp5oca3mpma16bkop2lca3hp2da19ca5dp2ha26mpma26ip2ca3cknolfa16dp2ha3dop5ia14bnpla4lpofdkp"
    "2da13jpoca3bp2ia2cp2ha12ep2ga4dp2fa3opja11bnpla5dp2ea3npja11jpoca5bp2ha2bp2ha10fp2fa7npndbjp2ea9bopka8ep6ka10k"
    "poba9emp2oia26bca7a5bimonlfa12eop6ka10bop2olmp3ha9hp2mba2fp2oa9kp2ga4np2ba8lp2ga4op2ba8jp2ka3hp2na9dp3eaip3fa1"
    "0kp2nmp3ia11bnp5ha12bkp3oea12cnp5ga11dop2oip3ea3o2ma4mp2mcaip2ocacp2ma3fp3ca3kp2nbfp2la3hp2la5lp2l2p2ha3ip2la5"
    "bnp5ca3ep2oba5cop3ja4bop2mca3ckp4fa5ep4nlop6oda5fop8hip2nba5bhknonkhba2mp2maa3op2fa5op2ea5np2da5mp2da5mp2ca5lp"
    "2ba5kp2ba5kp2a6fj2a120a6bd3a7jp2ha6cp3ba6jp2ka6bp3ea6fp2oa7kp2ka7op2fa6dp3ba6gp2na7jp2ka7mp2ia7np2ga7op2fa7p3e"
    "a7p3ea7op2fa7np2ga7lp2ia7ip2la7fp2oa7bp3ea7lp2ja7gp2oa7bp3ea7ip2la7bop2ca7ip2jaacd2ba7hp2ka7bop2da7jp2ka7dp3ba"
    "7np2ga7jp2la7ep3ba6bp3ea7np2ha7kp2ka7hp2na7fp2oa7ep3a7dp3ba6dp3ba6ep3a7fp2oa7ip2ma7lp2ja7op2ga6dp3ca6ip2ma7np2"
    "ha6ep3ba6kp2ja6cp3ca6ip2ja6a6fpoa13fpna9dkbaepna2eka5lpogdpmbkp2fa4hop2mpo2p2lda5bhop4lea8ckp3oha7cjp7nga5np2k"
    "epmenp2ha4gofaepnabjoba5ba2epna3ba9fpoa13ce2a151a8gn2ga16hp2ha16hp2ha16hp2ha16hp2ha16hp2ha10dp14da4dp14da4cl5n"
    "p2nl5ca10hp2ha16hp2ha16hp2ha16hp2ha16hp2ha16ej2ea28a3op2ha4cp3ca4ep2na5gp2ja5ip2fa5lp2ba5npla6p2ha5bj2ca4a2lm8"
    "ja4op8ma4op8ma114a3beba5copoda4ip3ja4hp3ia4bkolba2a7ip2fa7mp2ba6bp2ma7fp2ia7jp2ea7np2ba6cp2la7gp2ha7kp2da7opoa"
    "7dp2ka7hp2ga7lp2ca6bp2na7ep2ja7ip2fa7mp2ba6bp2ma7gp2ia7kp2ea7opoa7dp2la7hp2ha7lp2da7opoa7ep2ka7bc2ba7a6fknpomh"
    "ba9blp7nea7bmp4nop3oda6jp3iba2fop2nba4cp3ia5dp3ha4ip2oba6kp2na4mp2ja7fp3ca2bp3ea8op2fa2dp3ca8np2ia2ep3ba8lp2ja"
    "2fp3a9kp2ka2fp3a9kp2ka2ep3ba8lp2ja2dp3ca8np2ia2bp3ea8op2ga3np2ja7ep3da3ip2oa7kp2na4cp3ia5dp3ha5jp3iba2fop2oba5"
    "bmp4nop4ea7blp7oea10fknpomhba5a5ip4a5cmp5a4fop6a3hp3mgp3a3jp2jaep3a3jofa2ep3a3gca3ep3a8ep3a8ep3a8ep3a8ep3a8ep3"
    "a8ep3a8ep3a8ep3a8ep3a8ep3a8ep3a8ep3a8ep3a8ep3a8ep3a2a5bilnomjda9gop7kba6gp4onp4la5cop2lca2bip3ha4jp2nba5jp2na4"
    "mp2ha6dp3ba3ij2da6bp3ca13ep3a14kp2ka13fp3da12dop2ia12cop2ma12cnp2nba11cnp2nca11bnp2oca11bmp2oda11bmp2oda11bmp2"
    "oda11bmp2oea12lp3on9ha3np13ia3np13iaa5bhknomkga10gop7mda7gp4onp4oca5dp3lda3fop2la5jp2mba5fp3ba4km2ga7p3ea15p3e"
    "a14fp2oba13gop2ha10jlmop3ia11mp4nda12mp6lba12bdiop2oba14cop2ja15hp2oa15ep3ba2do3da7gp3ba2bp3ka6bnp2ma4jp3kda3e"
    "mp3fa5mp5np5ia6bkp8oha9cjlnonkhba5a10ep4da14np4da13hp5da12cp6da12lp2ip3da11fp2nbp3da10bop2eap3da10jp2ka2p3da9d"
    "p2oca2p3da9mp2ha3p3da8hp2ma4p3da7cop2da4p3da7kp2ja5p3da6fp2oba5p3da5bnp2fa6p3da5fp16ba2fp16ba2en10p3n3ba13p3da"
    "16p3da16p3da16p3da4a3fp11ma6gp11ma6ip2on8ka6kp2ha15lp2fa15np2ea15p3ca14bp3adhk2iea8dp2ojp6kba6fp11nba5fop2lfcb"
    "elp3ka7bda6ip3ea15np2ja15jp2ma15gp2na4b3a8ip2ma4mp2ia7lp2ka4ip2oba5fp3fa4cop2nea2bhp3la6fp4onp4oca7gop7lca9bhl"
    "npolfa6a6dino2liba10ip7oga8ip10ga6fp3ldabenp3ca5np2ka5bop2ia4ep2oba6hp2na4kp2ka8b3a4np2ea14bp3caeknpnkda6dp3bj"
    "p7ia5ep2ojp2omnp4ja4fp4ofa3clp3ea3fp4da6mp2ma3ep3ja7fp3ba2dp3ga7bp3da3op2ga7cp3da3lp2ja7fp3ba3fp3ea5bnp2la5mp2"
    "ogba2enp2oca5cop4nop4ha7cnp7ofa10glopomiba5akp13ma2kp13ma2jn10op2ma12bop2ia12hp2oba11bop2ia12hp2oba11bop2ia12h"
    "p2oba11bop2ia12hp2oba11bop2ia12hp2oba11bop2ia12hp2oba11bop2ia12hp2oba11bop2ia12hp2oba11bop2ia12hp2oba12op2ia10"
    "a5bhknomkga10fop7nea7ep4nmop3oca5bop2mda3eop2ma5gp3ca5ep3da4ip2ma7op2ga4hp2ma7op2ea4dp3ca5ep2oba5kp2mca3dnp2ia"
    "6blp3mkmp3ja9gp7fa8cmp9lba5cop2ngcbdhop2nba4kp2nba5cop2ia3bp3fa7hp2oa3ep3ba7ep3ca2fp3ca7fp3da2cp3ia7lp2oa4kp3i"
    "ba3ckp3ia4bmp4mlnp4ka6bkp9iba8cjlnonlica5a24bimopnkea10gop7lba7ip4onp4nba5ep3mea2bip3ka5mp2nba5fp3da3cp3ea7lp2"
    "ja3ep3ba7hp2na3fp3a8hp3ba2dp3da7lp3ca3op2la6ep4da3gp3kba3gop4da4lp4m2op2ip3ca4bjp7icp3ca6ekopnkeadp2oa15fp2ma4"
    "c3a8lp2ia4op2ga6cp3da4kp2nba4bmp2la5ep3mda2dmp3da6hp10ha8ip8ga10cjlo2mica6a2bkolba4hp3ia4ip3ja4copoda5beba60be"
    "ba5copoda4ip3ja4hp3ia4bkolba2a3gonea4cp3oa4dp4a5lp2ia6d2a69hi2ea4bp3ea4dp3ba4fp2la5hp2ha5kp2ca5mpna6opja5bp2fa"
    "6b2a5a15gja15bhopka13bhop3ka11biop4nfa9biop4mfa9cjp5kda9cjp4ojca11hp3ohba13hp3mea14dmp4mga14elp4nhba13elp4oica"
    "13dkp5kda13dkp4ka15cjp2ka17cjka23a3np12na6np12na6ln12la66ln12la6np12na6np12na83a3jga18lpohba15lp3ohba13fnp4oib"
    "a13fmp4oiba13dkp5jca13cjop4jca13bhop3ha14emp3ha12gmp4mda9bhop4lea9cjop4lea9dkp5kda11lp4kda13lp2jca15kjca34a4dk"
    "monliba7kp7ofa5jp3omnp4da3ep3jba2dnp2na3ip2na5ep3ba2ko2ia5bp3ea11bp3ea11ip3ba10hp3ka9bkp3nba8bnp3kba9kp3ga10bp"
    "3fa11ep2na12fp2la12ce2da29cda13gp2ma12op3ea11np3ea11enoia7a11cegh2gfca18cinp8miba13bjp13oha11cnp3niecbacdhmp3l"
    "ba8cop2nfa10enp2ma7bmp2mba12blp2ja6ip2nba14bnp2ea4bop2da4ekopnhad2ca2ep2la4hp2ka4hp6kmpla3lp2ca3lp2ea3gp3mjlop"
    "3la3gp2ga3opoa3bopoea3cmp2la3cp2ka2cp2la3gp2ga5ep2la4p2la2ep2ja3jpoa7opla4opma2fp2ia3lpma7npla4opla2fp2ia3mpma"
    "7mpla4p2ka2ep2ja3kpna7opla3bp2ja2dp2ka3ip2ca5cp2la3ep2ga2bp2na3ep2ka5jp2na3ip2ca3np2ba3mp2jdbdjp4gbfp2ma4jp2ga"
    "3eop7ip7da4ep2na4dnp4ofaiop3nea6mp2ha5fhigba3befda8ep3fa25ip3ha25kp3ngba7cgda13hp5nkjikmop2ja14cjp12ma16bfjmno"
    "pnmkhea8a8kp3ma15bp5ca14gp2op2ia14lp2ip2na13bp3bop2da12hp2lakp2ja12mp2hafp2oa11cp3cabp3ea10ip2na3lp2ka10np2ia3"
    "gp3ba8dp3da3bp3ga8ip2na5kp2la8op2ia5fp3ca6ep3nm6p3ha6jp13ma6op14da4fp3ca8op2ia4kp2ma9jp2na3bp3ha9ep3ea2gp3da10"
    "op2ja2lp2na11jp2oabp3ia11ep3fa2jp8nkhba7jp11ofa6jp2on4op5da5jp2la5bgop2na5jp2la7gp3ba4jp2la7bp3ea4jp2la7bp3da4"
    "jp2la7fp2oba4jp2la6eop2ha5jp2nj4kmp2oha6jp10nea7jp12mca5jp2la5cgop2oba4jp2la7cop2ja4jp2la8hp2oa4jp2la8dp3ba3jp"
    "2la8ep3ba3jp2la8kp2na4jp2la6ckp3ja4jp2on5p5nba4jp12mda5jp8onkfa5a7dimopnkica11bkp9iba8cnp11nba6bnp3mgcbdgmp3la"
    "6kp3jba6ip3ia4dp3ja9kp2oba3jp2oba9dp3ea3np2ia11e3ca2cp3fa17ep3da17fp3a18fp3a18ep3ca17cp3fa18op2ia11e3ca3jp2oba"
    "9dp3ea3dp3ja9kp2oba4kp3ja7ip3ia5bop3mgcbdgmp3la7dnp11nba8ckp9iba11dimopomica6a2jp7onkgba9jp11oha8jp3o4p6lba6jp"
    "2la5chnp3ka6jp2la7bkp3ga5jp2la9mp2na5jp2la9fp3fa4jp2la10mp2ia4jp2la10jp2ma4jp2la10hp2na4jp2la10fp2oa4jp2la10fp"
    "2oa4jp2la10hp2na4jp2la10jp2ma4jp2la10mp2ia4jp2la9fp3fa4jp2la9np2na5jp2la7bkp3ga5jp2la5dhnp3ka6jp3o4p6kba6jp11o"
    "ha8jp7onkgba7a2jp13ca3jp13ca3jp3n10ca3jp2la14jp2la14jp2la14jp2la14jp2la14jp2la14jp2on9fa4jp12ga4jp12ga4jp2la14"
    "jp2la14jp2la14jp2la14jp2la14jp2la14jp2la14jp2on10da3jp13da3jp13daa2jp13a4jp13a4jp3n10a4jp2la14jp2la14jp2la14jp"
    "2la14jp2la14jp2la14jp2la14jp12a5jp12a5jp2on9a5jp2la14jp2la14jp2la14jp2la14jp2la14jp2la14jp2la14jp2la14jp2la12a"
    "7dimopomiba11bkp8oiba8cnp11mba6bnp3mgcbdgnp3la6kp3ia7kp3ia4cp3ka9mp2oba3jp3ca9ep3ea3np2ja11d3ca2bp3fa17dp3da17"
    "fp3ba17fp3a7op7ka2ep3ca6op7ka2dp3ea6l5op2ka3op2ha11lp2ja3kp2oba10op2ha3ep3ia9hp3ca4mp3ia7fp3la5cop3mgebdflp3oc"
    "a6dop11oea8clp9mca11dimopomjea6a2jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa"
    "4jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa4jp2on10op2oa4jp16oa4jp16oa4jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa4jp2l"
    "a10hp2oa4jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa4jp2la10hp2oa2a2jp2la4jp2la4jp2la4jp2"
    "la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la4jp2la"
    "2a11hp2ma13hp2ma13hp2ma13hp2ma13hp2ma13hp2ma13hp2ma13hp2ma13hp2ma13hp2ma13hp2ma13hp2ma13hp2ma13hp2ma3jm2ia6hp2"
    "ma3kp2ka6ip2ma3ip2ma6kp2ja3fp3da4bop2ha3bop2nda2clp3ca4fp4onp4ha6hop7ja8cjlo2mjda5a2jp2la8bnp3ea3jp2la7bmp3ga4"
    "jp2la7lp3ha5jp2la6kp3ja6jp2la5ip3ka7jp2la4hp3la8jp2la3fp3mba8jp2la2dp3nba9jp2lacop2oca10jp2lamp3fa11jp2ljp4ma1"
    "1jp2op2op3ia10jp4odkp3da9jp4eabop2nba8jp3fa3fp3ja8jp2la5jp3ea7jp2la5bnp2oba6jp2la6ep3ka6jp2la7ip3ga5jp2la8np2o"
    "ca4jp2la8dp3la4jp2la9hp3haa2jp2la13jp2la13jp2la13jp2la13jp2la13jp2la13jp2la13jp2la13jp2la13jp2la13jp2la13jp2la"
    "13jp2la13jp2la13jp2la13jp2la13jp2la13jp2la13jp2la13jp2on9ia3jp12ka3jp12kaa2jp4ia11dp5a4jp4na11ip5a4jp5ea10op5a"
    "4jp2op2ka9ep2op3a4jp2kp2oba8kp2kp3a4jp2jmp2ga7bp3gp3a4jp2jhp2ma7gp2mfp3a4jp2jdp3ca6mp2hfp3a4jp2kanp2ia5cp3cfp3"
    "a4jp2kaip2oa5ip2mafp3a4jp2kacp3ea4np2hafp3a4jp2ka2lp2ka3ep3bafp3a4jp2ka2gp3ba2jp2ka2fp3a4jp2ka2bop2ga2op2fa2fp"
    "3a4jp2ka3jp2kaep2oa3fp3a4jp2ka3dp2oaip2ia3fp3a4jp2ka4np2dmp2da3fp3a4jp2ka4hp2jp2ma4fp3a4jp2ka4bp5ga4fp3a4jp2ka"
    "5lp4ba4fp3a4jp2ka5fp3ka5fp3a4jp2ka6op2ea5fp3a2a2jp3ja9cp3ea4jp4da8cp3ea4jp4ma8cp3ea4jp5ha7cp3ea4jp2mp2oca6cp3e"
    "a4jp2jlp2la6cp3ea4jp2kdp3fa5cp3ea4jp2lajp2oba4cp3ea4jp2labop2ja4cp3ea4jp2ma2hp3da3cp3ea4jp2ma3mp2ma3cp3ea4jp2m"
    "a3dp3ha2cp3ea4jp2ma4jp3cacp3ea4jp2ma4bnp2lacp3ea4jp2ma5fp3fbp3ea4jp2ma6kp2nbp3ea4jp2ma6cop2fp3ea4jp2ma7gp2nop2"
    "ea4jp2ma8mp5ea4jp2ma8dp5ea4jp2ma9ip4ea4jp2ma9bnp3ea2a7dimopomida12bkp9kba9cnp11nca7bnp3mgcbcgmp3nba6kp3jba5bjp"
    "3ka5dp3ja9jp3ca4jp2oba9cop2ja4np2ia11ip2na3cp3fa11fp3ba2ep3da11dp3da2fp3a12bp3ea2fp3a12bp3ea2ep3ca11dp3da2cp3f"
    "a11fp3ca3op2ia11ip2na4jp2oba9bop2ja4dp3ja9jp3da5kp3ja6bjp3ka6bnp3mgcbcgmp3nba7cnp11nca9bkp9kba12dimopomida7a2j"
    "p8nlga7jp11nea5jp2on4op5da4jp2la5cip3ma4jp2la7gp3fa3jp2la8np2ia3jp2la8kp2la3jp2la8kp2la3jp2la8np2ia3jp2la7fp3f"
    "a3jp2la5bhop2ma4jp2om4op5da4jp11nea5jp8olga7jp2la15jp2la15jp2la15jp2la15jp2la15jp2la15jp2la15jp2la13a7dimopomi"
    "da12bkp9kba9cnp11nca7bnp3mgcbcgmp3nba6kp3jba5bjp3ka5dp3ja9jp3ca4jp2oba9cop2ja4np2ia11ip2na3cp3fa11fp3ba2ep3da1"
    "1dp3da2fp3a12bp3ea2fp3a13p3ea2ep3ca11bp3da2cp3fa11ep3ba3op2ia4cd2ca3ip2na4jp2oba3bop2dabop2ia4dp3ja4ep2obip3da"
    "5kp3ja4hp2np3ja6bnp3mgcbdnp4nba7cnp11oca9bkp10oda11dimopomi2p2nba19kp2ka19bk3da2a2jp8olhba6jp11nfa5jp2on4op5ea"
    "4jp2la5bhop2nba3jp2la7fp3ga3jp2la8np2ia3jp2la8kp2la3jp2la8kp2la3jp2la8np2ja3jp2la7gp3ga3jp2la4bdjp3oba3jp13ea4"
    "jp11nfa5jp2on4op2oba6jp2la4ep3ha6jp2la5lp2oba5jp2la5dp3ja5jp2la6kp3ca4jp2la6cp3ka4jp2la7ip3da3jp2la7bop2ma3jp2"
    "la8hp3fa6gkmo2ljea9fnp8lca6fp5op5nca4cop2ngba2cip3ma4jp2oca6fp3ea3mp2ja8no2ha3mp2ja15jp2oda14ep3oica13ip5miea1"
    "1fop6ojca10fkop6ia12eimp4ia14dmp3ea14bmp2ka2cf3a9ip2ma2fp3ca8kp2la2bp3ka7ep3ia3jp3lfba2ciop2oca4lp5op6ga5bjp9m"
    "ea8cilnonljfa5akp16ea2kp16ea2jn6p3on6da9np2ha16np2ha16np2ha16np2ha16np2ha16np2ha16np2ha16np2ha16np2ha16np2ha16"
    "np2ha16np2ha16np2ha16np2ha16np2ha16np2ha16np2ha16np2ha16np2ha8a2jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10"
    "jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4"
    "jp2la10jp2ma4jp2la10jp2ma4ip2na10kp2la4hp3ba9np2ka4ep3ha8fp3ga5np3ea6cop2oba5fp4kecbeip4ha7hp12ka9dmp8nfa12gkn"
    "opnlhba6bp3ia11ep3falp2na11jp2obagp3da10op2ja2bop2ia9ep3ea3kp2na9jp2oa4ep3ea8op2ia5op2ja7ep3da5jp2oa7kp2na6dp3"
    "ea6op2ia7np2ka5fp3ca7hp2oa5kp2ma8cp3fa4op2ha9mp2ka3fp3ba9gp2oa3jp2la10bp3ea2op2ga11kp2jadp3ba11fp2naip2ka13op2"
    "dmp2fa13jp2ip2oa14ep5ja15np4ea15ip3na8cp3ga8op3a8fp3danp2ja7dp4ea7jp2oa2jp2na7hp4ia7np2ka2fp3ca6kp4la6bp3ga2bp"
    "3ga6opn2p2ba5fp3ca3mp2ja5dp2k2p2ea5jp2na4ip2na5hp2h2p2ia5np2ja4ep3ca4lp2e2p2ma4bp3fa5op2ga4op2b2p3ba3fp3ba5lp2"
    "ja3dp2na2mp2ea3jp2la6hp2na3hp2ja2ip2ia3np2ha6dp3ca2lp2fa2ep2ma2bp3da7op2ga2p3ba3p3bafp2oa8kp2jadp2ma4lp2eaip2k"
    "a8fp2magp2ia4hp2halp2ga8bp3akp2ea4dp2kaop2ca9mp2dnpoa6opocp2na10ip2hp2la6kp2hp2ja10ep2np2ha6gp2np2fa10bp5da6cp"
    "5ba11lp3oa8np3ma12hp3ka8jp3ia6afp3ia9gp3ga3jp3ea7cop2ka4bnp2nba6lp2oba5ep3ia5hp3fa7jp3da3cp3ka8bnp2ma3lp2oba9e"
    "p3hagp3ea11ip2ocnp2ja12bnp2np2nba13dp5ea15jp3ka15bnp3oca14jp5la13ep3hp3ga11bop2kakp2oca10kp2ocacop2la9gp3ga3gp"
    "3ha7cop2la5lp3ca6lp2oca5cop2ma5hp3fa7gp3ha3dp3ka9lp3da2mp2oba9bop2mabop2nba9bop2ma2fp3ia9jp3ea3lp3ca7dp3ja4cp3"
    "ka7mp2oba5ip3ea5fp3ga6bnp2ma4bnp2ma8fp3ga3ip3da9lp2obacop2ja10cp3hajp2oba11hp2odp3ga13np2op2ma14ep5da15kp3ja16"
    "ep3ca16dp3ca16dp3ca16dp3ca16dp3ca16dp3ca16dp3ca16dp3ca16dp3ca8aep15ga2ep15ga2dn10mop3da13bop2ia14lp2ma14hp3da1"
    "3dp3ha14np2ma14ip3da13dp3ha13bnp2ma14ip2oca13ep3ga13bnp2la14jp2oca13ep3ga13bnp2ka14jp2nba13ep3da13bnp2om2n9ga2"
    "dp15ha2dp15haa3op5fa4op5fa4op2kj2da4op2da7op2da7op2da7op2da7op2da7op2da7op2da7op2da7op2da7op2da7op2da7op2da7op"
    "2da7op2da7op2da7op2da7op2da7op2da7op2da7op2da7op2da7op2kj2da4op5fa4op5faep2ja7bp2na8lp2ca7hp2ga7dp2ka8opoa8kp2"
    "da7gp2ha7cp2la8np2ba7jp2ea7fp2ia7bp2ma8mp2ca7ip2fa7ep2ka8opoa8lp2da7hp2ha7dp2la8opoa8kp2ea7gp2ia7cp2ma8np2ba7i"
    "p2fa7bc2bafp6a4fp6a4dj2kp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp3a7cp"
    "3a7cp3a7cp3a7cp3a7cp3a4dj2kp3a4fp6a4fp6a3a5kp2oa9cp4ga8jp2npna7cp2jfp2ga6jp2canpna5bopla2gp2fa4ip2ea2bopma3bop"
    "ma4ip2ea2hp2fa4bp2ma2de2a6de2a155p13np13nl13ka2gp2ma7lp2ea6copla7hp2da7g2da182a4bhmnpnlga8fop7oda5fp4lkmp3nba3"
    "bop2lca3dop2ha3bfjmba5ip2la13gp2ma11bemp2na6chjmop5na4bkp10na3bmp4nlifgp2na3hp3jca4fp2na3lp2ka6gp2na3lp2ga6kp2"
    "na3jp2ja5ep3na3fp3icbdip4na4lp8ip2na4bkp5ofep2na6dgihfa8a2np2ga15np2ga15np2ga15np2ga15np2ga15np2gadknpnjca7np2"
    "g2p7ga6np2jp3mop4fa5np4ga3fop2na5np3fa5ep3ga4np2na7lp2la4np2ia7gp2oa4np2ha7ep3ba3np2fa7dp3ca3np2ha7ep3ba3np2ja"
    "7gp2oa4np2na7mp2la4np3ga5ep3ga4np4ga3fop2na5np2kp2omop4fa5np2ehp7ga6np2eaeknpnjca5a5dino2mjca8ip8ja6jp4nmop3ka"
    "4dp3lca2bjp3ea3lp2ma6kp2ka2cp3ea6chda3gp2oa13ip2ma13jp2la13ip2ma13gp2oa13dp3ea6difba3lp2la6kp2la3dp3lba2bip3ea"
    "4jp4nmop3ka6ip8ja8djno2mjda4a13np2ga15np2ga15np2ga15np2ga15np2ga7glo2mibanp2ga5bmp6nbnp2ga5mp4n2p2lnp2ga4hp3lb"
    "a2clp4ga4np2la6mp3ga3dp3ea6fp3ga3gp2oa7bp3ga3ip2ma8op2ga3jp2la8mp2ga3ip2ma8op2ga3hp2oa7bp3ga3dp3ea6gp3ga4np2la"
    "6mp3ga4fp3lba2cmp4ga5mp4n2p2lmp2ga5bmp6nblp2ga7glo2mibalp2ga2a5djno2lica9ip8ha7jp3olmop3ha5dp3ia3bjp3ca4lp2ia6"
    "mp2ja3cp3ba6ep2na3gp2ma7bp3ca2ip14da2jp14ea2ip2mg11ba2gp2na14dp3ba14mp2ja6fnjfa4dp3jba3eop2ja5jp3omknp3oca6ip8"
    "nca8cimo2nkfa5a5bhkmkha4eop4la3bnp5ha3fp3gb3a3ip2la7jp2ja7jp2ja4lp9elp9ehj2np2nj3da3jp2ja7jp2ja7jp2ja7jp2ja7jp"
    "2ja7jp2ja7jp2ja7jp2ja7jp2ja7jp2ja7jp2ja7jp2ja7jp2ja7jp2ja4a5glo2mibalp2ga5bmp6nclp2ga5lp4n2p2m2p2ga4fp3lca2clp"
    "4ga4np2la6mp3ga3dp3ea6fp3ga3gp2oa8p3ga3ip2ma8np2ga3jp2la8mp2ga3ip2ma8op2ga3gp2oa7bp3ga3dp3fa6gp3ga4np2mba4bnp3"
    "ga4gp3nfc2fnp4ga5kp8jmp2ga6jp6kamp2ga7chjkida2mp2ga15np2ga6ca7bp3ea4dlpga6ip3ba4jp3jdb2dkp3ia5bmp10la8iop6ohba"
    "10egi2geba6a2np2fa14np2fa14np2fa14np2fa14np2fa14np2faelo2mjba6np2fhp6oda5np2jp2onp4na5np3nea2bkp3ga4np3ca5np2j"
    "a4np2ka6ip2ma4np2ha6gp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4"
    "np2ga6fp2na4np2ga6fp2na4np2ga6fp2na2a2homda3cp3la3cp3ka4fmkca20np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga"
    "4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga2a4eca6mp2ga4dp3la4bnp2ia5chfa24np2ga5np2ga5np2ga5np2ga5"
    "np2ga5np2ga5np2ga5np2ga5np2ga5np2ga5np2ga5np2ga5np2ga5np2ga5np2ga5np2ga5np2ga5np2ga5op2ea4fp3ca2gnp3ma3hp3oda3"
    "homjba4a2np2ga13np2ga13np2ga13np2ga13np2ga13np2ga5fp3ia3np2ga4ep3ka4np2ga3dop2la5np2ga2cnp2mba5np2gabnp2nba6np"
    "2gbmp2oca7np2gkp2oda8np2op3ja9np7ea8np3mnp2oba7np2mbep3la7np2ga2ip3ha6np2ga3mp3da5np2ga3cop2nba4np2ga4fp3ja4np"
    "2ga5jp3fa3np2ga5bnp2oca2np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np"
    "2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga2a2np2daflo2kca3eknomia7np2eip5ocaip6nba5np2ip2nop3kfp2onp4ja5np2"
    "olca2gp3o2fa2cmp3ca4np2nba4jp3fa4cp3ea4np2ja5fp3ba5np2ga4np2ga5ep2oa6mp2ha4np2ga5ep2oa6lp2ha4np2ga5ep2oa6lp2ha"
    "4np2ga5ep2oa6lp2ha4np2ga5ep2oa6lp2ha4np2ga5ep2oa6lp2ha4np2ga5ep2oa6lp2ha4np2ga5ep2oa6lp2ha4np2ga5ep2oa6lp2ha4n"
    "p2ga5ep2oa6lp2ha4np2ga5ep2oa6lp2ha2a2np2daeknomjba6np2ehp6oda5np2hp2onp4na5np2onea2bkp3ga4np3ca5np2ja4np2ka6ip"
    "2la4np2ha6gp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2n"
    "a4np2ga6fp2na4np2ga6fp2na2a5dino2njda9ip8ja7jp4n2p4ka5dp3lca2bkp3ea4lp2ma6kp2ma3cp3ea6dp3ea2gp2oa8mp2ia2ip2ma8"
    "kp2ja2jp2la8jp2ka2ip2ma8kp2ja2gp2oa8mp2ia2dp3ea6cp3ea3lp2la6kp2na4dp3lba2bkp3ea5jp4nmp4ka7ip8ja9djno2njda5a2np"
    "2eadknpnjca7np2egp7ga6np2ip3mop4fa5np4ga3fop2na5np3fa5ep3ga4np2na7lp2la4np2ia7gp2oa4np2ha7ep3ba3np2fa7dp3ca3np"
    "2ha7ep3ba3np2ja7gp2oa4np2na7mp2la4np3ga5ep3ga4np4ga3fop2na5np2jp2omop4fa5np2g2p7ga6np2gadknpnjca7np2ga15np2ga1"
    "5np2ga15np2ga15np2ga15km2fa13a5glo2mibalp2ga5bmp6nclp2ga5mp4n2p2m2p2ga4fp3lba2clp4ga4np2la6mp3ga3dp3ea6fp3ga3g"
    "p2oa7bp3ga3ip2ma8op2ga3jp2la8mp2ga3ip2ma8op2ga3gp2oa7bp3ga3dp3ea6gp3ga4np2la6mp3ga4fp3lba2cmp4ga5mp4n2p2lnp2ga"
    "5bmp6nbnp2ga7glo2mibanp2ga15np2ga15np2ga15np2ga15np2ga15np2ga15km2fa2a2np2eahmp2a3np2ekp4a3np2kp5a3np3ohcaca3n"
    "p3da7np2ka8np2ha8np2ga8np2ga8np2ga8np2ga8np2ga8np2ga8np2ga8np2ga8np2ga8np2ga6a4bilnonkea7gp8la5fp3okjmp3ka4mp2"
    "lba3fp3ca2bp3da5hifba3p3ga12mp3ida10dp5olhca7dmp7lca7chlop4oba10dkp3ia5ba6lp2la2elola6jp2ka2dp3ha4ep3ga3kp3nk2"
    "mp3mba4kp8mba6ekmo2mkea4a2en2ma6fp2na6fp2na6fp2na4lp8clp8chjlp2oj3ba2fp2na6fp2na6fp2na6fp2na6fp2na6fp2na6fp2na"
    "6fp2na6fp2na6fp2oa6dp3da6op2omnca3fp5fa4dknonga2np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np"
    "2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6gp2na4lp2ia6jp2na4jp2nba4cop2na4gp3lba2dmop2na"
    "5mp4nop2hp2na5dnp6hdp2na6bimo2leadp2na2cp3fa7bp3famp2ka7gp2obagp2oba6lp2ka2bp3fa5bp3ea3kp2ka5gp2na4fp2oba4lp2i"
    "a5op2fa3cp3da5jp2ka3gp2ma6ep2oba2mp2ha7np2facp3ba7ip2jagp2la8cp2oakp2fa9mp2dopoba9gp2kp2ja10bp5ea11lp3na12fp3i"
    "a6bp3fa5fp3da5ip2na2lp2ja5ip3ha5mp2ja2hp2na5mp3ka4bp3fa2cp3ca3bp4oa4ep3ba3np2ga3fp2kp2da3ip2la4jp2ja3jp2ep2ha3"
    "mp2ga4ep2na3mpmaopla2bp3ca4bp3cabp2ialpoa2fp2na6lp2gafp2fahp2daip2ia6gp2jajp2badp2gamp2ea6cp2nampma3opkbp2oa8n"
    "p2cp2ia3kpndp2ka8ip2ip2da3gp2ip2ga8ep2opoa4cp2op2ca9op3ka5np3ma10kp3ga5ip3ia10gp3ca5ep3ea5aip2oca5ep3fa3np2ka5"
    "np2ka4ep3ea3hp2oba5jp2na2bop2ga6bop2gajp2la8fp2ncp3ca9lp2op2ha10cop3na12mp3ha11fp4oba9bop2kp2ka9kp2jbop2fa7ep3"
    "cagp2nba5bnp2ia3np2ja5jp2oba3ep3ea3dp3fa5kp2nba2mp2la6cop2iacp3fa7bp3gamp2ka7gp2obagp2oba6lp2ka2bp3fa5bp3ea3kp"
    "2ka5hp2na4ep3ba4mp2ia5op2fa3cp3ca5ip2la3hp2la6dp3ba2mp2ga7mp2gacp2oba7hp2kahp2ka8bp2oalp2ea9kp2ep2na10fp2mp2ia"
    "11op4ca11jp3ma12dp3ga12fp2oba12kp2ka12ep3da9gm2p3ka10lp4mba10mo2mhba9a2op11ka4op11ka4lm7np3ia12lp2ma12ip2oca11"
    "ep3ga11bop2ka12lp2nba11hp3da11ep3ha11bnp2la12lp2oca11hp3ea11dp3ia11bnp3nm8a3dp12oa3dp12oa2a7cjmnha7fp4ha6bop2o"
    "lfa6hp2nca8jp2ha9kp2fa9lp2ea9lp2ea9lp2ea9mp2ea8bop2da6cemp2na7op3mca7op2ha9op3nda8dlp2na9bop2da9mp2ea9lp2ea9lp"
    "2ea9lp2ea9kp2fa9jp2ha9hp2nba8bop2okea7fp4ha8cjmnhaa3en2ia6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2j"
    "a6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6"
    "ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja6ep2ja3afomkda8fp4ha7dkop3da8blp2ja9ep2ma9cp2na9bp2na9bp2na9bp2na9bp2"
    "oa10p3da9kp2nfca7blp4ca8ep3ca6blp4ca6kp2neba7p3da8bp3a9bp2na9bp2na9bp2na9cp2na9ep2ma8blp2ja6dknp3da6fp4ha7fomk"
    "da7a4cjl2fa14eop4ja4bi2fa5mp6ia3ep2ha4ep2odeop2jc2mp2fa4hp2ha2ep7nba4jp2da3dmp4ofa5de2ba5gkmjca104a11eg2da16bp"
    "2oca16ip2ga16bopla17hpoca58kp3ma15bp5ca14gp2op2ia14lp2ip2na13bp3bop2da12hp2lakp2ja12mp2hafp2oa11cp3cabp3ea10ip"
    "2na3lp2ka10np2ia3gp3ba8dp3da3bp3ga8ip2na5kp2la8op2ia5fp3ca6ep3nm6p3ha6jp13ma6op14da4fp3ca8op2ia4kp2ma9jp2na3bp"
    "3ha9ep3ea2gp3da10op2ja2lp2na11jp2oabp3ia11ep3fa9cd2a17gp3ja15fp2lp2ia13ep2laip2ha11dopnba2lp2fa55kp3ma15bp5ca1"
    "4gp2op2ia14lp2ip2na13bp3bop2da12hp2lakp2ja12mp2hafp2oa11cp3cabp3ea10ip2na3lp2ka10np2ia3gp3ba8dp3da3bp3ga8ip2na"
    "5kp2la8op2ia5fp3ca6ep3nm6p3ha6jp13ma6op14da4fp3ca8op2ia4kp2ma9jp2na3bp3ha9ep3ea2gp3da10op2ja2lp2na11jp2oabp3ia"
    "11ep3fa27bkpoic2p2ba11ip7na12mpgbhnpoea12efba62kp3ma15bp5ca14gp2op2ia14lp2ip2na13bp3bop2da12hp2lakp2ja12mp2haf"
    "p2oa11cp3cabp3ea10ip2na3lp2ka10np2ia3gp3ba8dp3da3bp3ga8ip2na5kp2la8op2ia5fp3ca6ep3nm6p3ha6jp13ma6op14da4fp3ca8"
    "op2ia4kp2ma9jp2na3bp3ha9ep3ea2gp3da10op2ja2lp2na11jp2oabp3ia11ep3fa6cg2fa17bnp2ea17ep2la18jp2da17bnpka59kp3ma1"
    "5bp5ca14gp2op2ia14lp2ip2na13bp3bop2da12hp2lakp2ja12mp2hafp2oa11cp3cabp3ea10ip2na3lp2ka10np2ia3gp3ba8dp3da3bp3g"
    "a8ip2na5kp2la8op2ia5fp3ca6ep3nm6p3ha6jp13ma6op14da4fp3ca8op2ia4kp2ma9jp2na3bp3ha9ep3ea2gp3da10op2ja2lp2na11jp2"
    "oabp3ia11ep3fa7dimopnkica11bkp9iba8cnp11nba6bnp3mgcbdgmp3la6kp3jba6ip3ia4dp3ja9kp2oba3jp2oca9dp3ea3np2ia11e3ca"
    "2cp3fa17ep3da17fp3ba17fp3a18ep3ca17cp3fa18op2ia11d3ba3kp2oba9dp3ea3dp3ja9jp2oa5lp3ia7hp3ia5cop3mfcbcfmp3ma7dop"
    "11nca8clp9jba11djmp2olhda16hpda19jpomda17egkpma19dpoa16cjknpma16ep2okca7a10g3ba13fp2ma14mp2da13ep2ha14lpma45jp"
    "13ca3jp13ca3jp3n10ca3jp2la14jp2la14jp2la14jp2la14jp2la14jp2la14jp2on9fa4jp12ga4jp12ga4jp2la14jp2la14jp2la14jp2"
    "la14jp2la14jp2la14jp2la14jp2on10da3jp13da3jp13daa8d2ca14kp3fa12jp2lp2ea10ip2hampoda8gp2ka2bnpoca41jp13ca3jp13c"
    "a3jp3n10ca3jp2la14jp2la14jp2la14jp2la14jp2la14jp2la14jp2on9fa4jp12ga4jp12ga4jp2la14jp2la14jp2la14jp2la14jp2la1"
    "4jp2la14jp2la14jp2on10da3jp13da3jp13daa4bg3a5jp2ja4bopnba4ip2ea4bopja23jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2"
    "la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la5jp2la3a12fg2ca18cp2oba1"
    "8jp2fa18cp2ka19ipoba62dimopomida12bkp9kba9cnp11nca7bnp3mgcbcgmp3nba6kp3jba5bjp3ka5dp3ja9jp3ca4jp2oba9cop2ja4np"
    "2ia11ip2na3cp3fa11fp3ba2ep3da11dp3da2fp3a12bp3ea2fp3a12bp3ea2ep3ca11dp3da2cp3fa11fp3ca3op2ia11ip2na4jp2oba9bop"
    "2ja4dp3ja9jp3da5kp3ja6bjp3ka6bnp3mgcbcgmp3nba7cnp11nca9bkp9kba12dimopomida7a10cdca19ip3ia17hp2lp2ga15fp2jakp2f"
    "a13ep2ma3mp2ea59dimopomida12bkp9kba9cnp11nca7bnp3mgcbcgmp3nba6kp3jba5bjp3ka5dp3ja9jp3ca4jp2oba9cop2ja4np2ia11i"
    "p2na3cp3fa11fp3ba2ep3da11dp3da2fp3a12bp3ea2fp3a12bp3ea2ep3ca11dp3da2cp3fa11fp3ca3op2ia11ip2na4jp2oba9bop2ja4dp"
    "3ja9jp3da5kp3ja6bjp3ka6bnp3mgcbcgmp3nba7cnp11nca9bkp9kba12dimopomida7a7bkomfa2poa14jp4ifpla14opgjp4ea14f2a2fmn"
    "fa61dimopomida12bkp9kba9cnp11nca7bnp3mgcbcgmp3nba6kp3jba5bjp3ka5dp3ja9jp3ca4jp2oba9cop2ja4np2ia11ip2na3cp3fa11"
    "fp3ba2ep3da11dp3da2fp3a12bp3ea2fp3a12bp3ea2ep3ca11dp3da2cp3fa11fp3ca3op2ia11ip2na4jp2oba9bop2ja4dp3ja9jp3da5kp"
    "3ja6bjp3ka6bnp3mgcbcgmp3nba7cnp11nca9bkp9kba12dimopomida7a11bg3a18ip2ja17bopnba17hp2ea17bopja55jp2la10jp2ma4jp"
    "2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10j"
    "p2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4jp2la10jp2ma4ip2na10kp2la4hp3ba9np2ka4ep3ha8fp3ga5np3ea6cop2oba5fp"
    "4kecbeip4ha7hp12ka9dmp8nfa12gknopnlhba6a9g3ba12fp2ma13mp2da12ep2ha13lpma45bhmnpnlga8fop7oda5fp4lkmp3nba3bop2lc"
    "a3dop2ha3bfjmba5ip2la13gp2ma11bemp2na6chjmop5na4bkp10na3bmp4nlifgp2na3hp3jca4fp2na3lp2ka6gp2na3lp2ga6kp2na3jp2"
    "ja5ep3na3fp3icbdip4na4lp8ip2na4bkp5ofep2na6dgihfa8a7d2ca13kp3fa11jp2mp2ea9ip2hbmpoda7gp2ja2copoca41bhmnpnlga8f"
    "op7oda5fp4lkmp3nba3bop2lca3dop2ha3bfjmba5ip2la13gp2ma11bemp2na6chjmop5na4bkp10na3bmp4nlifgp2na3hp3jca4fp2na3lp"
    "2ka6gp2na3lp2ga6kp2na3jp2ja5ep3na3fp3icbdip4na4lp8ip2na4bkp5ofep2na6dgihfa8a4cmolfagpma8mp7ja7bp2d2jopmca7bfea"
    "4ba44bhmnpnlga8fop7oda5fp4lkmp3nba3bop2lca3dop2ha3bfjmba5ip2la13gp2ma11bemp2na6chjmop5na4bkp10na3bmp4nlifgp2na"
    "3hp3jca4fp2na3lp2ka6gp2na3lp2ga6kp2na3jp2ja5ep3na3fp3icbdip4na4lp8ip2na4bkp5ofep2na6dgihfa8a4eg2ea13dp2oba13ip"
    "2ga14npna14dp2ga45bhmnpnlga8fop7oda5fp4lkmp3nba3bop2lca3dop2ha3bfjmba5ip2la13gp2ma11bemp2na6chjmop5na4bkp10na3"
    "bmp4nlifgp2na3hp3jca4fp2na3lp2ka6gp2na3lp2ga6kp2na3jp2ja5ep3na3fp3icbdip4na4lp8ip2na4bkp5ofep2na6dgihfa8a5dino"
    "2mjca8ip8ja6ip4nmop3ka4dp3lca2bjp3ea3lp2ma6kp2ka2cp3ea6dhda3gp2oa13ip2ma13jp2la13hp2ma13fp2oa13cp3ea6dieba3lp2"
    "la6kp2la3ep3kba2bip3fa4jp4mlop3ka6hp8ka8djnp2njda12nma15p2oja12bghnpga14jpia11gjkopga11kp2nia5a9dg2fa14mp2fa13"
    "ep2ka14lpoca13dp2ga48djno2lica9ip8ha7jp3olmop3ha5dp3ia3bjp3ca4lp2ia6mp2ja3cp3ba6ep2na3gp2ma7bp3ca2ip14da2jp14e"
    "a2ip2mg11ba2gp2na14dp3ba14mp2ja6fnjfa4dp3jba3eop2ja5jp3omknp3oca6ip8nca8cimo2nkfa5a7cd2ba13dop2mba11copmoplba9"
    "bnpocep2la8bmp2da2hp2ja45djno2lica9ip8ha7jp3olmop3ha5dp3ia3bjp3ca4lp2ia6mp2ja3cp3ba6ep2na3gp2ma7bp3ca2ip14da2j"
    "p14ea2ip2mg11ba2gp2na14dp3ba14mp2ja6fnjfa4dp3jba3eop2ja5jp3omknp3oca6ip8nca8cimo2nkfa5a4dg2ea4np2ea3fp2ja4mpnb"
    "a3ep2ea20np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga4np2ga"
    "2a9cg2fa14jp2ia13cp2na14ip2da13bopia48dino2njda9ip8ja7jp4n2p4ka5dp3lca2bkp3ea4lp2ma6kp2ma3cp3ea6dp3ea2gp2oa8mp"
    "2ia2ip2ma8kp2ja2jp2la8jp2ka2ip2ma8kp2ja2gp2oa8mp2ia2dp3ea6cp3ea3lp2la6kp2na4dp3lba2bkp3ea5jp4nmp4ka7ip8ja9djno"
    "2njda5a7bd2ba13cnp2oca11bmponpnba9bmp2dcopmba8lp2fa2ep2la45dino2njda9ip8ja7jp4n2p4ka5dp3lca2bkp3ea4lp2ma6kp2ma"
    "3cp3ea6dp3ea2gp2oa8mp2ia2ip2ma8kp2ja2jp2la8jp2ka2ip2ma8kp2ja2gp2oa8mp2ia2dp3ea6cp3ea3lp2la6kp2na4dp3lba2bkp3ea"
    "5jp4nmp4ka7ip8ja9djno2njda5a5fnokdakpia8cp8ea8gpmcelopka9cfda52dino2njda9ip8ja7jp4n2p4ka5dp3lca2bkp3ea4lp2ma6k"
    "p2ma3cp3ea6dp3ea2gp2oa8mp2ia2ip2ma8kp2ja2jp2la8jp2ka2ip2ma8kp2ja2gp2oa8mp2ia2dp3ea6cp3ea3lp2la6kp2na4dp3lba2bk"
    "p3ea5jp4nmp4ka7ip8ja9djno2njda5a9cg2fa14kp2ha13cp2ma14jp2da13bopia45np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6"
    "fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6fp2na4np2ga6gp2na4lp2ia6jp2na4jp2nba4c"
    "op2na4gp3lba2dmop2na5mp4nop2hp2na5dnp6hdp2na6bimo2leadp2na2a4glonlea7lp6ia5hp2kefmp2ea4opma3bopla3bp2ha4kpna3d"
    "p2fa4jp2a3dp2fa4jp2a3bp2ha4kpna4opma3bopla4hp2jdelp2ea5lp6ja7glo2lfa144a3beba5copoda4ip3ja4hp3ia4bkolba74";
static unsigned char P_PEQ[46408];
static const Fonte F_PEQ = {G_PEQ, 121, D_PEQ, P_PEQ, 46408, 30};
static const Glifo G_MED[] = {
    {32,0,0,0,51,12,0}, {45,24,19,0,32,24,0}, {46,17,9,0,42,17,456}, {47,20,46,0,11,20,609}, {48,35,38,0,13,35,1529}, {49,22,38,0,13,22,2859},
    {50,33,38,0,13,33,3695}, {51,34,38,0,13,34,4949}, {52,35,38,0,13,35,6241}, {53,33,38,0,13,33,7571}, {54,34,38,0,13,34,8825}, {55,30,38,0,13,30,10117},
    {56,34,38,0,13,34,11257}, {57,34,39,0,12,34,12549}, {58,17,28,0,23,17,13875}, {65,39,38,0,13,39,14351}, {66,34,38,0,13,34,15833}, {67,38,38,0,13,38,17125},
    {68,38,38,0,13,38,18569}, {69,32,38,0,13,32,20013}, {70,31,38,0,13,31,21229}, {71,39,38,0,13,39,22407}, {72,39,38,0,13,39,23889}, {73,15,38,0,13,15,25371},
    {74,30,38,0,13,30,25941}, {75,37,38,0,13,37,27081}, {76,29,38,0,13,29,28487}, {77,48,38,0,13,48,29589}, {78,40,38,0,13,40,31413}, {79,40,38,0,13,40,32933},
    {80,34,38,0,13,34,34453}, {81,40,41,0,13,40,35745}, {82,34,38,0,13,34,37385}, {83,34,38,0,13,34,38677}, {84,35,38,0,13,35,39969}, {85,38,38,0,13,38,41299},
    {86,39,38,0,13,39,42743}, {87,54,38,0,13,54,44225}, {88,38,38,0,13,38,46277}, {89,38,38,0,13,38,47721}, {90,35,38,0,13,35,49165}, {97,30,28,0,23,30,50495},
    {98,33,38,0,13,33,51335}, {99,31,28,0,23,31,52589}, {100,33,38,0,13,33,53457}, {101,31,28,0,23,31,54711}, {102,21,40,0,11,21,55579}, {103,33,39,0,23,33,56419},
    {104,32,38,0,13,32,57706}, {105,14,40,0,11,14,58922}, {106,16,51,-2,11,14,59482}, {107,30,38,0,13,30,60298}, {108,14,38,0,13,14,61438}, {109,47,28,0,23,47,61970},
    {110,32,28,0,23,32,63286}, {111,32,28,0,23,32,64182}, {112,33,39,0,23,33,65078}, {113,33,39,0,23,33,66365}, {114,21,28,0,23,21,67652}, {115,29,28,0,23,29,68240},
    {116,19,35,0,16,19,69052}, {117,32,28,0,23,32,69717}, {118,31,28,0,23,31,70613}, {119,44,28,0,23,44,71481}, {120,30,28,0,23,30,72713}, {121,31,39,0,23,31,73553},
    {122,30,28,0,23,30,74762},
};
static const char D_MED[] =
    "a3hp16la6hp16la6hp16la6hp16la6hp16la6hp16la6b18a291a6cikjea11fop4ka9cop6ha8hp7na8kp8a8ip7na8ep7ja9jp5nba10gmon"
    "jba5a12be6ca12fp6ea12jp6ba12np5la12cp6ha12gp6da12kp5oa13op5ka12dp6ga12hp6ca12lp5na12bp6ja12ep6fa12ip6ba12mp5ma"
    "12bp6ia12fp6ea12jp5oa13np5la12dp6ha12hp6da12lp5oa13op5ka12ep6fa12ip6ba12mp5ma12bp6ia12fp6ea12jp6ba12np5la12cp6"
    "ha12gp6da12kp5oa13op5ka12dp6ga12hp6ca12lp5na12bp6ja12ep6fa12ip6ba12mp5ma12bp6ia12fp6ea12jp5oa13np5la12cp6ha12a"
    "12chlmopomlhca22fmp11mfa18ckp15lca15cop17oda13cop19oda11bnp21nba10ip9mihimp9ia9dp8oea5dnp8da8jp7oca7bnp7ka7bop"
    "7fa9ep8ba6gp7ma11lp7ga6kp7fa11fp7la6np7ba11bp7oa5bp7ma13lp7ca4fp7ka13jp7fa4gp7ha13hp7ha4hp7ga13fp7ia4ip7fa13ep"
    "7ja4jp7ea13ep7ka4jp7ea13ep7ka4ip7fa13ep7ja4hp7ga13fp7ia4gp7ha13gp7ha4fp7ja13jp7fa4cp7ma13lp7ca5op7ba11bp7oa6lp"
    "7fa11fp7la6gp7ma11lp7ha6bp8ea9ep8ba7kp7oca7bnp7ka8dp8nea5dnp8ea9ip9mihimp9ja10bnp21oba11dop19oda13dop17oda15cl"
    "p15lca18fmp11nfa22chlmopomlhca12a9dmp8a11hp10a9clp11a8fop12a6bjp14a5dnp15a5kp8op7a5kp6ndlp7a5kp5jbalp7a5kp3ofa"
    "3lp7a5kp2lca4lp7a5kpha6lp7a5hda7lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14"
    "lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a14lp7a3a10bfjmnopnmkgca19cjp12lfa16hp16l"
    "ba13kp18oca11jp20oca9fp22la8bnp8lhe2hkp9fa7gp7ofa6enp7la7kp7fa8dp8ba6op6la10jp7da5bp7ha10fp7fa5cp7ea10dp7fa6b7"
    "a11ep7da24hp7ba24np6ma24gp7ga23dp7na23cnp7fa22bnp7ja22bnp7ma22cnp7nba21cnp7nca21dop7oca21eop7nca21fp8nca21gp8n"
    "ca21hp8mba21ip8mba21jp8mba21kp8lba20blp8lba20bmp9gf15a6lp25oa6np25oa6np25oa6np25oa6np25oa6np25oa3a11dgkmnponmj"
    "fba20fmp11ojca16cmp15oga14eop18ja12ep21ja10bop22ea9jp8ojgefhmp8na8bp8jba6gp8ea7gp7ka9ip7ia7jp7ba9bp7ka7ko6la11"
    "mp6ma26mp6la25bp7ia25ip7da24gp7ja21bdgmp7oba17hp13mca18hp11nha20hp9nea22hp11lhca19hp14ia18fl3mop10mba22bfmp8ka"
    "25hp8ea25jp7la25dp7oa26p8ca4fm7fa11bp8ca4fp7ka11fp8a5cp8fa9cop7na6mp8iba6fnp8ha6gp10ljhiknp9oca7lp24ga8bnp22ja"
    "10bmp20ia12bip17nea15cjop12mgba18beilnoponmjgda11a17bnp9ba23jp10ba22dp11ba22mp11ba21hp12ba20cop12ba20lp13ba19f"
    "p14ba18bop6mp7ba18jp6ndp7ba17ep7edp7ba17np6kadp7ba16hp6obadp7ba15cp7ga2dp7ba15lp6ma3dp7ba14gp7ca3dp7ba13bop6ia"
    "4dp7ba13kp6na5dp7ba12ep7ea5dp7ba12np6ka6dp7ba11ip6oba6dp7ba10dp7ga7dp7ba10mp6la8dp7ba9gp7ca8dp7ba8bop6ia9dp7ba"
    "8gp29ma4hp29ma4hp29ma4hp29ma4hp29ma4hp29ma4ce17ip7fe3da22fp7ba26fp7ba26fp7ba26fp7ba26fp7ba26fp7ba6a5cp22la9ep2"
    "2la9fp22la9gp22la9ip22la9jp22la9lp6jg15fa9mp6da25np6ba25p7a25bp6na25cp6ma25ep6ka25fp6ja2bglno2nlhca13hp6hbip10"
    "kca11ip6gmp13fa10jp6op15ha9lp23ea8mp10nmop10oba7np7ogca3bgop8ia7bdgilopkba7bkp7oa13ba10bnp7ea24fp7ia25p7ka25mp"
    "6ma25lp6ma25np6la5jo6na11bp7ja5ip7da10hp7ga5fp7la9cp8ba5bop7kba6enp7ka7jp8oifdehkp9ca7bnp22ia9eop20ka11eop18kb"
    "a12clp16ha16fmp11ojca19cgkmoponmjfba10a12bgkmnponlhda21ckp11mfa18hop14lca15lp17oda13kp19oda11jp21nba9dp10mlmop"
    "9ja9mp7ohba4fnp8ba7gp7nca7bmp7ha7mp7da9cp7la6cp7ia11il6ka6ip7ba25lp6la26op6ha4cilno2mkfba11cp7fa2dlp9ohba9fp7c"
    "agp13nca8gp7bhp15oda7hp7ep17nba6ip7op4ol2mp10ja6jp10oga4bip9ca5jp9mca7dop7ja5ip8oca9gp7na5hp8ha11lp7ca4gp8ba11"
    "hp7ea4ep7na12ep7fa4bp7na12dp7fa5mp7a12gp7ea5jp7da11jp7ca5ep7la10cop6oa7np7fa9lp7ja7gp8ha6clp8da8np8mgdceiop8ka"
    "9dp22oca10gp21ea12gp18ofa14enp15mca16bhnp11mfa21eilnopomlhda11acp26fa2cp26fa2cp26fa2cp26fa2cp26fa2cp26fa2bg18n"
    "p7ea20dp7ma21kp7fa20dp7ma21kp7fa20dp7ma21lp7fa20dp7ma21lp7fa20dp7ma21lp7fa20dp7ma21lp7fa20dp7ma21lp7fa20dp7ma2"
    "1lp7fa20dp7ma21lp7ea20ep7ma21lp7ea20ep7ma21lp7ea20ep7ma21lp7ea20ep7ma21lp7ea20ep7ma21lp7ea20ep7ma21lp7ea20ep7m"
    "a17a11cgkmnponmjgca20flp12kea16clp16jba13dop18nca11dop20nba10mp22ka9gp8ngca2dhop8da8mp7lba6cnp7ja7bp7oba8dp7na"
    "7dp7ja10mp7a7dp7ga10jp7ba7p7ga10kp6oa8np6ja10np6la8hp6oca8fp7ea8bnp6mca6dop6la10fp7ohdb2ejp7oca11eop18nca13cjo"
    "p14oiba16cmp12lba16fmp16kda13jp20ha10cmp9olmop9kba8mp7oiba4ckp8ka7hp7oca8ep8fa5bop7ea10hp7ma5fp7ma12op7ca4ip7i"
    "a12lp7fa4jp7ia12lp7ha4ip7la12op7ga4gp8da10fp8da4bp8nba8dop7na6kp8ohba4cjp9ha6bop10om2op10ma8eop22nca9dop20mca1"
    "1bkp18iba14djop12oica18bfilnoponmkhea11a45eilnopomkgca20bhop11mea17eop15lca14hp18oda12hp20oda10fp22nba9np8njge"
    "fiop8ka8hp8jba5bkp8da7np7ha9jp7ka6cp7ma10bnp7ca5gp7fa11gp7ga5hp7ca11dp7ja5jp7a13p7na5ip7ba11bp8ba4hp7ea11fp8ca"
    "4fp7ka11mp8da4bp8fa9hp9fa5lp7ofa7hp10ga5ep9kfdacfmp11fa6kp18lp7fa6bnp16lep7ea7cnp14nbep7da8blp12kbagp7ba10fmp8"
    "lfa3ip6na13cgik2igca5lp6ka25bp7ha25fp7ea5co7ja11mp6na7op6oba9hp7ha7kp7la8fp8ca7ep8mea4cjp8ia9mp9ol2mp9nba9cp22"
    "fa11fp20ga13gp18ha15enp14nea17bhnp10oiba21eimno2nljea13a6cikjea11fop4ka9cop6ha8hp7na8kp8a8ip7na8ep7ja9jp5nba10"
    "gmonjba181cikjea11fop4ka9cop6ha8hp7na8kp8a8ip7na8ep7ja9jp5nba10gmoniba5a13bp10ha27fp10na27kp11da25bp12ia25gp12"
    "na25lp13da23bp7mp6ja23gp6mhp6oa23lp6idp7ea21bp7faop6ja21gp7bakp6oa21lp6ma2gp7fa19cp7ia2cp7ka19hp7fa3np7ba18mp7"
    "ba3jp7ga17cp7ma4fp7la17hp7ia4bp8ba16mp7ea5lp7ga15cp7oa6gp7ma15hp7ka6cp8ca14mp7fa7mp7ha13cp8ba7hp7ma13hp7la8cp8"
    "ca12np25ia11dp26na11ip27da10np27ia9dp28oa9ip29ea8np7ib13mp7ja7dp8ca13hp7oa7ip7na14cp8fa6np7ia15np7ka5ep8da15ip"
    "7oba4jp7na16dp8fa4op7ja17np7la3ep8ea17ip8ba2jp7oa18dp8gaa3jp15onmifba12jp20ojca10jp22oha9jp24ia8jp25fa7jp25nba"
    "6jp7hf6hjop9fa6jp7da8bjp8ka6jp7da10lp7ma6jp7da10dp7na6jp7da10bp7na6jp7da10bp7la6jp7da10ep7ha6jp7da10kp6oba6jp7"
    "da9hp7ga7jp7da5bdfmp7ja8jp23ga9jp20mhba10jp20khca10jp23lda8jp25ga7jp7gf6gilp9fa6jp7da9dlp7oba5jp7da11mp7ia5jp7"
    "da11cp7oa5jp7da12np7da4jp7da12kp7ea4jp7da12lp7fa4jp7da12op7ea4jp7da11ip8da4jp7da9bip8oa5jp7hf6gikop9ja5jp27ca5"
    "jp26ha6jp25ja7jp23oga8jp21ojca9jp16onmifba8a14cgkmno2nmkhda24hnp12nhba19gnp16oga16blp20lba13cmp22mba11bnp24nba"
    "10lp12o2p12ja9hp9oieba2bdiop9ea7bp9kba8bip8ma7ip8ia12ip8da5bop7ka14lp7ja5gp7oba14ep7ma5kp7ia16np7ba4op7ca16cd7"
    "ba3dp7ma29fp7ja29gp7ga29ip7fa29jp7ea29jp7ea29ip7fa29gp7ga29fp7ja29dp7ma30op7ba16cd7ba4kp7ha16np7ba4gp7nba14ep7"
    "na5bp8ja14lp7ja6jp8ha12jp8da6cp9jba8bjp8la8ip9oida3bdiop9da9lp12o2p12ia10bnp24ka12cnp22la14blp20ja17gop16nfa19"
    "bhnp12mga24chkmno2nmkgca12a3jp13onmliea18jp19okda15jp22kda13jp24ga12jp25ja11jp26ja10jp7lk4lmnp12ga9jp7da7bejp1"
    "0da8jp7da10bkp8la8jp7da12jp8da7jp7da13lp7ka7jp7da13cp8ba6jp7da14kp7ea6jp7da14ep7ia6jp7da14bp7la6jp7da15np6na6j"
    "p7da15lp7a6jp7da15kp7ba5jp7da15jp7ca5jp7da15jp7ca5jp7da15kp7ba5jp7da15lp7a6jp7da15np6na6jp7da14bp7la6jp7da14ep"
    "7ia6jp7da14kp7ea6jp7da13cp8ba6jp7da13lp7ka7jp7da12ip8da7jp7da10bkp8la8jp7da8diop8oda8jp7lk5lmop11ga9jp26ja10jp"
    "25ja11jp24ga12jp22kda13jp19okda15jp13onmkhda15a3jp24la6jp24la6jp24la6jp24la6jp24la6jp24la6jp7ih16fa6jp7da23jp7"
    "da23jp7da23jp7da23jp7da23jp7da23jp7da23jp7da23jp7gf15ca7jp23ga7jp23ga7jp23ga7jp23ga7jp23ga7jp23ga7jp7da23jp7da"
    "23jp7da23jp7da23jp7da23jp7da23jp7da23jp7da23jp7da23jp7ig16fa6jp24ma6jp24ma6jp24ma6jp24ma6jp24ma6jp24ma3a3jp24e"
    "a5jp24ea5jp24ea5jp24ea5jp24ea5jp24ea5jp7ih16ca5jp7da22jp7da22jp7da22jp7da22jp7da22jp7da22jp7da22jp7da22jp7da22"
    "jp7da22jp22ja7jp22ja7jp22ja7jp22ja7jp22ja7jp22ja7jp7hf14da7jp7da22jp7da22jp7da22jp7da22jp7da22jp7da22jp7da22jp"
    "7da22jp7da22jp7da22jp7da22jp7da22jp7da22jp7da19a14cgklno2nmkgda25gmp12mgba20fnp16ofa18jp20kba14blp22mba13mp24m"
    "ba11jp12o2p12ja10gp9ojeba2bdiop9ea8bop8kca8bjp8ma8hp8ja12jp8ea6bop7la14lp7ja6fp7oca14ep7na6jp7ia16ij7a6np7ca29"
    "cp7na30fp7ja30gp7ha30hp7fa30ip7ea9dp15ha4jp7ea9dp15ha4ip7fa9dp15ha4hp7ga9dp15ha4gp7ia9dp15ha4ep7la9dn8p7ga5p8b"
    "a16bp7fa5lp7ga16ep7da5hp7na16ip7ba5cp8ia14bop6la7jp8ga13lp7ha7cp9jba9emp7oba8ip9oida4bflp9ha10mp12onop11na11co"
    "p24oca12cnp22oda14blp20nda17gnp17jba19bhnp12oica24cgkmnopnmlhea13a3jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7d"
    "a15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7"
    "ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7ig15jp7ga6jp31ga6jp31ga6jp31ga6jp31ga6jp31ga6jp31ga6jp7da15fp7ga6"
    "jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da1"
    "5fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga6jp7da15fp7ga3a3jp7da6jp7da6jp7da6jp7da"
    "6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6j"
    "p7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da6jp7da3a19lp6oa22lp6oa"
    "22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6"
    "oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa22lp6oa4ep7ha9lp6oa4ep7ha9lp6oa4ep7ia9lp6oa4dp7ka9np6na4bp7ma8bp7la5np7ea"
    "7ip7ia5jp7nda5fp8ea5ep9jgegkp8na7lp21ga7dop19ma9ep18nba10enp15lba12biop11mga16bfimnoponlhea10a3jp7da13dp9ea4jp"
    "7da12cop8ga5jp7da11bnp8ia6jp7da11lp8ka7jp7da10jp8mba7jp7da9hp8nba8jp7da8fp8oca9jp7da7dop8ea10jp7da6cnp8ga11jp7"
    "da5bmp8ia12jp7da5kp8ka13jp7ca4hp8ma14jp7ca3ep8nba14jp7ca2cop7oca15jp7ba2mp8ea16jp7bajp8ga17jp7bep8la18jp7cnp9e"
    "a17jp7kp10nba16jp19ja16jp20ea15jp12np7nba14jp11gdp8ja14jp10ha2ip8ea13jp9ia3bnp7oba12jp8ka5ep8ka12jp7la7jp8fa11"
    "jp7da7bnp7oba10jp7da8ep8ka10jp7da9jp8fa9jp7da9bop7oba8jp7da10fp8la8jp7da11kp8ga7jp7da11bop7oca6jp7da12fp8la6jp"
    "7da13lp8ga5jp7da13cop7oca4jp7da14gp8laa3jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20"
    "jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da20jp7da"
    "20jp7da20jp7da20jp7da20jp7da20jp7da20jp7ig15da4jp23ha4jp23ha4jp23ha4jp23ha4jp23ha4jp23haa3jp11ha16bp12a6jp11ma"
    "16gp12a6jp12da15lp12a6jp12ia14cp13a6jp12na14hp13a6jp13ea13mp13a6jp13ja12cp14a6jp6np6oa12hp6mp7a6jp6nlp6ea11np6"
    "jp7a6jp6nhp6ka10dp6mip7a6jp6odp6oba9ip6ijp7a6jp6oaop6fa9np6ejp7a6jp6oakp6la8dp6oajp7a6jp7agp7ba7jp6lakp7a6jp7a"
    "cp7ga7op6hakp7a6jp7a2mp6ma6ep7cakp7a6jp7baip7ca5jp6na2lp7a6jp7badp7ha5op6ia2lp7a6jp7ba2np6la4ep7ea2lp7a6jp7ba2"
    "jp7ba3ip6oa3lp7a6jp7ca2ep7ea3mp6ja3lp7a6jp7ca3np6ia2bp7ea3lp7a6jp7ca3ip6ma2ep6oa4lp7a6jp7ca3dp7a2ip6ia4lp7a6jp"
    "7ca4mp6dalp6da4lp7a6jp7ca4hp6haop5na5lp7a6jp7ca4cp6kdp6ia5lp7a6jp7ca5lp5ogp6ca5lp7a6jp7ca5gp6lp5ma6lp7a6jp7ca5"
    "bp12ha6lp7a6jp7ca6kp11ca6lp7a6jp7ca6fp10la7lp7a6jp7ca6bop9ga7lp7a6jp7ca7jp9ba7lp7a6jp7ca7ep8la8lp7a6jp7ca8op7f"
    "a8lp7a6jp7ca8ip6oba8lp7a6jp7ca8dp6ka9lp7a3a3jp8fa15lp7da6jp8oba14lp7da6jp9ja14lp7da6jp10da13lp7da6jp10ma13lp7d"
    "a6jp11ha12lp7da6jp11oca11lp7da6jp12la11lp7da6jp13fa10lp7da6jp13oba9lp7da6jp6nlp6ja9lp7da6jp6oep7da8lp7da6jp7al"
    "p6ma8lp7da6jp7bep7ha7lp7da6jp7calp6oca6lp7da6jp7cadp7ka6lp7da6jp7da2kp7fa5lp7da6jp7ea2cop6nba4lp7da6jp7ea3ip7i"
    "a4lp7da6jp7fa3bnp7da3kp7da6jp7fa4fp7la3kp7da6jp7fa5lp7ea2kp7da6jp7fa5cp7na2jp7da6jp7fa6hp7gaip7da6jp7fa7np6nah"
    "p7da6jp7fa7ep7g2p7da6jp7fa8jp6ngp7da6jp7fa8bop6jp7da6jp7fa9gp6op7da6jp7fa10lp13da6jp7fa10cp13da6jp7fa11ip12da6"
    "jp7fa12np11da6jp7fa12ep11da6jp7fa13kp10da6jp7fa13bop9da6jp7fa14gp9da6jp7fa15lp8da3a14cgkmno2nmkgca26gnp12nha22"
    "gnp16nga18bkp20lba15cmp22nca13bnp24nba12kp12o2p12la11hp9oidba3diop9ia9bop8jba8bjp9ca8ip8ha12gp8ja7bop7ja14ip8c"
    "a6gp7oba14bnp7ha6kp7ha16hp7la6op7ba16bp7oa5dp7ma18lp7ea4fp7ja18ip7ga4gp7ga18gp7ha4ip7fa18fp7ia4jp7ea18ep7ja4jp"
    "7ea18ep7ja4ip7fa18fp7ia4gp7ga18gp7ha4fp7ja18ip7ga4dp7ma18lp7ea5op7ba16bop6oa6kp7ha16gp7la6gp7nba15np7ha6bop7ja"
    "14ip8ca7ip8ha12gp8ja8bop8jba8bip9ca9hp9oida4dhnp9ia11lp12o2p12la12bnp24nba13cmp22nca15bkp20lba18gnp16oga22gnp1"
    "2nhba25cgkmno2nmkhca14a3jp15nmkgca13jp20lea11jp22lba9jp23nca8jp24nba7jp25ka7jp7ig5ikmp10da6jp7da8emp8la6jp7da1"
    "0lp8ba5jp7da10cp8fa5jp7da11kp7ia5jp7da11hp7ja5jp7da11fp7ka5jp7da11hp7ja5jp7da11jp7ia5jp7da11np7ga5jp7da10ip8ca"
    "5jp7da9hp8na6jp7da5cegnp9ga6jp25na7jp24oda7jp24fa8jp22nda9jp20oiba10jp17okgba12jp7ge6dcba16jp7da25jp7da25jp7da"
    "25jp7da25jp7da25jp7da25jp7da25jp7da25jp7da25jp7da25jp7da25jp7da22a14cgkmno2nmkgca26gnp12nha22gnp16nga18bkp20lb"
    "a15cmp22nca13bnp24nba12kp12o2p12la11hp9oidba3diop9ia9bop8jba8bjp9ca8ip8ha12gp8ja7bop7ja14ip8ca6gp7oba14bnp7ha6"
    "kp7ha16hp7la6op7ba16bp7oa5dp7ma18lp7ea4fp7ja18ip7ga4gp7ga18gp7ha4ip7fa18fp7ia4jp7ea18ep7ja4jp7ea18ep7ja4ip7fa1"
    "8fp7ia4gp7ga18gp7ha4fp7ja18ip7fa4dp7ma18lp7ea5op7ba5bnp5ja3bop6oa6kp7ha6ep6ea2gp7ka6gp7nba6hp5nbanp7ga6bop7ja7"
    "kp5jip8ca7ip8ha6bnp13ja8bop8jba5dp12oba9hp9oida3cmp11ha11lp12o2p12la12bnp24mba13cmp22oca15bkp22fa17gnp20oda18g"
    "np12np6nba19cgkmno2nmkgcaip6la33lp6ia32bnp6fa32dk6ja3a3jp15omlhda13jp20nga11jp22mca9jp23oea8jp24oda7jp25na7jp7"
    "ig5ijlp10ga6jp7da8ckp8na6jp7da10jp8ca5jp7da10bnp7ga5jp7da11jp7ia5jp7da11gp7ja5jp7da11fp7ka5jp7da11ip7ia5jp7da1"
    "1kp7ga5jp7da10ep8fa5jp7da9dnp7oba5jp7da5bdfkp9ja6jp26ca6jp25ha7jp24ja8jp23ia9jp21lca10jp21ea11jp7ge5kp7ma11jp7"
    "da5cp8fa10jp7da6jp7na10jp7da6bop7ga9jp7da7ip7nba8jp7da7bop7ha8jp7da8hp7oba7jp7da8bop7ia7jp7da9gp8ca6jp7da10np7"
    "ja6jp7da10gp8da5jp7da11np7la5jp7da11fp8ea4jp7da12mp7maa11cfjmnoponlieba19ekp12ojca15clp17ha13eop19mba10eop21mb"
    "a8bop23ia8kp9oljikmp10da6bp8nga6cip8ja6gp7oca9fp7oa6kp7ga11jp7ca5lp7da11fp7ea5mp7fa12c7ba5lp7ka25ip8ja24dp9ohc"
    "a22lp11mifba18cop14nida16eop16njda14cmp18kca14gnp17ofa15ekop16fa17dhkop13da20chlp10ma23biop8ea24cnp7ja4b8a13ep"
    "7la4mp6na14p7na4kp7ca12bp7ma4ip7ia12gp7la4dp8ha10dop7ia5np8kea6ciop8da5gp10nlj2kmp10ma7mp25da7cnp23ha9cnp21ha1"
    "1bjp18nea14djop13mga18behln2oponmjgca10acp30ma3cp30ma3cp30ma3cp30ma3cp30ma3cp30ma3bh11lp7jh10fa15ip7ea26ip7ea2"
    "6ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7e"
    "a26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea26ip7ea13a3jp7da14cp7ka6j"
    "p7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14"
    "cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6"
    "jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6jp7da14cp7ka6ip7ea14dp7ja6hp7ga14fp7ia6fp7la1"
    "4kp7ha6dp8ea12ep8ea7np7nba10bnp7oa8jp8mda8dmp8ka8cp10jda4dip10da9ip12n2p12ja10bmp24nba11bnp22nca13cmp20mca16ip"
    "18ia19biop12oica23dhlmnopnmlhda13ajp7oba17cp8ga2ep8fa17hp8ba3np7ka17mp7la4ip7oba15cp8ga4dp8fa15gp8ba5np7ka15lp"
    "7la6ip7oa14bp8fa6cp8fa13gp8ba7mp7ka13kp7ka8hp7oa12bp8fa8cp8fa11fp7oba9lp7ja11kp7ka10gp7oa11op7fa10bp8ea9ep7oa1"
    "2lp7ja9jp7ka12fp7oa9op7ea12bop7ea7ep7oa14kp7ja7ip7ja14fp7oa7np7ea15op7da5cp7oa16jp7ia5hp7ja16ep7ma5lp7ea17op7c"
    "a4op6na18jp7ga3ep7ia18dp7ka3ip7da19np6oa3mp6na20ip7dabp7ia20dp7hafp7da21mp6lajp6na22hp7bnp6ia22cp7gp7da23mp6np"
    "6na24hp13ha24bp13ca25lp11ma26gp11ha26bp11ca27kp9ma14akp7ma12dp8ca12op7ia2fp8ba11gp8fa11cp8ea2cp8ea11kp8ja11gp8"
    "ba3mp7ia11op8na11jp7la4ip7la10cp10ca10np7ha4ep7oa10gp10fa9bp8da4bp8da9kp10ja9fp7oa6lp7ha9op10na9ip7ka6hp7ka8cp"
    "12ba8mp7ga6dp7oa8gp5op6fa7bp8ca7op7ca7kp5mnp5ja7ep7na8kp7ga7np5jlp5ma7hp7ja8gp7ja6cp6hip6ba6lp7fa8cp7na6gp6egp"
    "6fa6op7ba9np7ba5kp6cdp6ia5dp7ma10jp7fa5np5oa2p6ma5gp7ia10fp7ia4cp6ka2mp6ba4kp7ea10bp7ma4gp6ha2jp6ea4np7ba11mp7"
    "ba3jp6ea2fp6ia3cp7la12ip7da3np6ba2cp6la3fp7ha12ep7ga2bp6la4np5oa3ip7da12bp7ja2ep6ha4jp6da2lp6oa14lp6ma2hp6ea4f"
    "p6ga2op6ka14hp7a2kp5oa5bp6jabp7ga14dp7danp5la6mp5maep7ca15op6fbp6ha6ip5oahp6na16kp6idp6da6ep6cjp6ja16gp6kgp5oa"
    "7bp6fmp6fa16cp6mjp5ka8mp5iop6ba17np6mp5ha8ip5mp6ma18jp12da8ep12ia18fp11oa10p12ea18bp11ka10lp10oa20mp10ga10hp10"
    "la20ip10ca10dp10ha20ep9na12op9da20bp9ja12lp8oa22lp8ga12hp8ka11a2dp8ma14dp8ja5ip8ha13mp7nba6mp8ca11hp8ea7dp8la1"
    "0cp8ja9ip8ga9mp7nba10mp7oca7hp8ea11dp8la6cop7ja13ip8fa5lp7nba14mp7na4fp8ea15dp8ha3np7ja17ip7obagp7nba18mp7hanp"
    "7ea19dp7ohp7ja21ip14nba22mp13ea23dp12ja25ip10nba26mp9ea27ep8na28lp9ha26hp11da24dp12ma24np13ia22jp15da20ep7okp7"
    "nba18bnp7gbop7ja18kp7na2ip8ea16gp8ea2bnp7nba14cop7ka4fp8ja14lp7oca5lp8fa12hp8ga6cop7oba10dp8ka8gp8ka10np7oba9l"
    "p8fa8jp8fa10cop7oba6ep8ka12gp8la5bnp7nba13lp8ga4kp8ea14cop7oca2gp8ja16hp8laahp8ia16ip8ha3np8ca14cop7na4ep8ka14"
    "jp8fa5lp8da12cp8la6cp8la12jp8ca7ip8ea10cp8ia8bnp7ma10kp7oba9fp8fa8dp8ga11lp7na8lp7ma12dp8ga6ep8ea13jp7oba5mp7k"
    "a14bop7ia4ep7oca15gp7oba3mp7ha17mp7ia2ep7nba17dp7obalp7fa19jp7hcp7la20bop6njp7da21gp14ja23mp12oba23ep12ga25kp1"
    "0ma26cop9ea27hp8ka29np7ca29lp7a30lp7a30lp7a30lp7a30lp7a30lp7a30lp7a30lp7a30lp7a30lp7a30lp7a30lp7a30lp7a30lp7a1"
    "5a2cp28ja5cp28ja5cp28ja5cp28ja5cp28ja5cp27oba5bh12g5f2np7fa25hp7ja25fp7nba24cop7da24bnp7ia25kp7ma25gp7oca24cop"
    "7ga25mp7ka25ip7oba24dp8ea24bnp7ja25jp7nba24fp8da24cop7ha25lp7la25hp7oca24dp8fa25mp7ka25ip7nba24ep8ea24bnp7ga25"
    "kp7ja25gp7ma25cop6oca25mp7if4g14ea6hp27ka5bp28ka5bp28ka5bp28ka5bp28ka5bp28ka3a9bhknopo2mjgba16ekp12kda13kp16ia"
    "10blp18ka9mp20ga7hp9mklnp8oba5bop7iba4enp7ga5emp6fa7cp7la8cfhkja9mp6ma22mp6oa20bhp7oa13bdfhiknp9oa10flnp16oa7b"
    "iop19oa6dnp14op6oa5bnp10omjgckp6oa5jp7ojeba5kp6oa5op6nca8kp6oa4cp7ea9mp6oa4ep7ba8cp7oa4dp7ea8lp7oa4bp7mba5clp8"
    "oa5mp7ojhgikp10oa5hp16mp6oa6mp14lep6oa6cnp12mcep6oa7bjp10jbaep6oa9chlno2nlhca3ep6oa3a3lp6na25lp6na25lp6na25lp6"
    "na25lp6na25lp6na25lp6na25lp6na25lp6na25lp6na25lp6na4djlnonlhca12lp6na2ckp9jba10lp6nacnp11oda9lp6nbnp13oda8lp6n"
    "ip15nba7lp24ja7lp10iecdfmp9ca6lp8oea6jp8ia6lp8da8jp7na6lp7ka9cp8ca5lp7da10kp7ga5lp7a11gp7ia5lp6na11ep7ja5lp6la"
    "11dp7ka5lp6la11dp7ka5lp6na11ep7ja5lp7a11gp7ia5lp7ea10kp7ga5lp7la9cp8ca5lp8da8jp7na6lp8oea6jp8ia6lp10jecdgmp9ca"
    "6lp24ja7lp6nop15nba7lp6lep14oda8lp6lafop11oda9lp6la2dmp9jba10lp6la4ejlo2nlhca9a10bfjmno2nmjfba17cjp11ojba14hp1"
    "5ofa12kp18ha10kp20ga8gp22ca6bop8idb2djp8ja6ip7oda6dop7ba4bop7ea8fp7fa4ep7ma10np2nligca4ip7fa10e2ba9lp7ca22mp7a"
    "23op6na23op6na23np7a23lp7ca22ip7fa10fgdba8ep7ma10np3nlida4bop7ea8fp7fa5ip7oda6dop7ba5bp9idb2dip8ja7gp21oca8kp2"
    "0ga10kp18ha12hp15ofa14cjp11ojba17bfjmno2nmjfba9a21bp7ia24bp7ia24bp7ia24bp7ia24bp7ia24bp7ia24bp7ia24bp7ia24bp7i"
    "a24bp7ia12dimnpnlica3bp7ia10clp9jbabp7ia9fp12lb2p7ia8gp14kbp7ia7dp16gp7ia7mp16op7ia6fp9kec2fkp10ia6mp8ga6gp9ia"
    "5cp8fa8gp8ia5fp7na10np7ia5jp7ga10hp7ia5lp7da10ep7ia5mp7ba10cp7ia5np6oa12p7ia5op6oa12p7ia5np7ba10cp7ia5mp7da10e"
    "p7ia5kp7ga10hp7ia5hp7na9bop7ia5dp8ga8hp8ia6np8ga6hp9ia6gp9kfc2flp10ia6bnp24ia7ep16fp7ia8hp14lap7ia9gp12mbap7ia"
    "10dlp9jba2p7ia12dimnpnlica4p7ia3a10bfkmnponlhda18ckp11mfa15hp15lba12kp17nda10jp19nba8gp9omnp9la7bop7kca3bgop7e"
    "a6ip7fa7bnp6ma6op6ja9ep7ca4ep7ba10mp6ga4ip6ma11ip6ka4lp6ol11np6ma4mp25na4op26a4op26a4np26a4lp6ka23jp6oa23fp7ca"
    "22bp7ka10gjgeba8kp7ha8dop4olea5cp8lda4bhp8ca6ip10nmnp9ja8lp20nba8blp18nca11ip16lba13ckp12kda17bfjmnoponkhba9a1"
    "3bcba15fkop4nliba8dnp9oa8dp11la7bop11ha7jp12ea7op12ba6ep7ogcacea7gp7ha12hp7da12hp7ba12hp7ba7hp18a2hp18a2hp18a2"
    "hp18a2hp18a2gm4op7nm5a7hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7"
    "ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba12hp7ba7a9dimnpnlica4np6ja10clp9jba2np6ja9fp12ncanp6"
    "ja8gp14nbnp6ja7dp16kop6ja7mp24ja6fp9kec2fkp10ja6mp8ea6fp9ja5cp8ga8hp8ja5gp7na9bop7ja5jp7ha10hp7ja5lp7da10ep7ja"
    "5mp7ba10cp7ja5op6oa12p7ja5op6oa12op6ja5np7ba10bp7ja5mp7ca10dp7ja5kp7fa10gp7ja5hp7ma10mp7ja5dp8ea8fp8ja6np7oea6"
    "eop8ja6hp9idb2dip10ja6bop24ja7ep16fop6ja8hp14kaop6ja9gp12lbaop6ja10ckp8oia3op6ja12bgjlmkigba4op6ja25p7ia24cp7g"
    "a11ega11gp7fa7dhlp3ga9cop6oba6lp7jca6fnp7ka7fp9mkj2lnp8oca8kp22ha9blp20ha12ip17ofa14dkp13niba17bfjlnopo2nkhea1"
    "1a3lp6la24lp6la24lp6la24lp6la24lp6la24lp6la24lp6la24lp6la24lp6la24lp6la24lp6la4cjlnpnmida11lp6la2bkp9kba9lp6la"
    "cnp11nda8lp6lbnp13nba7lp6lip15ka7lp6np17ca6lp10ligjmp9ia6lp8mda5gop7ma6lp7oba7hp8a6lp7ga9op7ba5lp7ca9lp7ca5lp6"
    "oa10ip7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp"
    "7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca2a4"
    "bhl2iba7cnp4oca6lp6ma6p8ca4bp8ca5mp6na6dp6ea7cko2lda63lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp"
    "6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6n"
    "a3a6bhl2iba9cnp4oca8lp6ma8p8ca6bp8ca7mp6na8dp6ea9cko2lda73mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6n"
    "a8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8mp6na8"
    "mp6na8mp6na8mp6na8np6ma7dp7la5bfnp7ia3ep11ea3ep10na4ep10ea4ep9ga5ep7mda6ep2onlida8a3lp6na22lp6na22lp6na22lp6na"
    "22lp6na22lp6na22lp6na22lp6na22lp6na22lp6na22lp6na8bmp7nba3lp6na8lp7oca4lp6na7jp8ea5lp6na6hp8fa6lp6na5fp8ha7lp6"
    "na4dop7ja8lp6na3cop7la9lp6na2bmp7mba9lp6na2lp7nba10lp6najp7oca11lp6nip8ea12lp15fa13lp14oba13lp15la13lp16ga12lp"
    "17ca11lp8o2p7ma11lp8efp8ia10lp7fa2jp8ea9lp6na3bnp7nba8lp6na4ep8ka8lp6na5ip8fa7lp6na6mp7oca6lp6na6dp8la6lp6na7h"
    "p8ha5lp6na8lp8da4lp6na8cop7ma4lp6na9gp8ja3lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp"
    "6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6n"
    "a6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na6lp6na3a3lp6fa4fkmonlga9ejmopnlgba10lp6ga2dmp7nda5emp8oga9lp6gadop9"
    "nba3fp12ia8lp6hcop11la2fp14ga7lp6ijp13dbop14oba6lp6lp14kip16ha6lp9njgimp8op3kh2jop8ma6lp8ia5gp9mca4cmp8a6lp7la"
    "7jp8da6cop7ca5lp7da7dp7ka8kp7da5lp7a9p7ha8ip7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8"
    "hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp"
    "6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga8hp7da5lp6na9p7ga"
    "8hp7da2a3lp6ga4cjlnpnmida11lp6ha2ckp9kba9lp6hacnp11nca8lp6hbnp13nba7lp6hip15ja7lp6jop16ca6lp10ligjmp9ha6lp8mda"
    "5gop7la6lp7oba7hp7oa6lp7fa9op7a6lp7ba9lp7ba5lp6oa10ip7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5l"
    "p6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10"
    "hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca2a10bfjmno2nmjeba18cjp11oiba15hp15ofa13kp18ia11kp20ha9gp22ea7bop8i"
    "db2djp8na7ip7oea6gp8ga5bop7ea8gp7na5ep7ma10np7ca4ip7fa10hp7ga4lp7ca10dp7ja4mp7a11cp7ka4op6na12p7ma4op6na12p7ma"
    "4np7a11cp7ka4lp7ca10dp7ja4ip7fa10hp7ga4ep7ma10np7ca4bop7ea8gp7na6ip7oca6dop7ga6bp8oidabdjp8na8gp22ea9kp20ia11k"
    "p18ia13hp15ofa15cjp11oiba18bfjmno2nmjfba10a3lp6la4djlnonlhca12lp6la2ckp9jba10lp6lacnp11oda9lp6lbnp13oda8lp6lip"
    "15nba7lp6op17ja7lp10iecdfmp9ca6lp8oea6jp8ia6lp8da8jp7na6lp7ka9cp8ca5lp7da10kp7ga5lp7a11gp7ia5lp6na11ep7ja5lp6l"
    "a11dp7ka5lp6la11dp7ka5lp6na11fp7ja5lp7a11gp7ia5lp7ea10kp7ga5lp7la9cp8ca5lp8da8kp7na6lp8oea6kp8ia6lp10jecdgmp9c"
    "a6lp24ja7lp6njp15nba7lp6nbop13oda8lp6nadop11oda9lp6na2clp9jba10lp6na4ejlo2nlhca12lp6na25lp6na25lp6na25lp6na25l"
    "p6na25lp6na25lp6na25lp6na25lp6na25lp6na25c8a22a9dimnpnlica4p7ia10dlp9jba2p7ia9gp12ncap7ia8gp14nbp7ia7dp16kp7ia"
    "7np24ia6gp9kec2fkp10ia6mp8ga6gp9ia5cp8fa8gp8ia5gp7na10np7ia5kp7ga10hp7ia5mp7da10ep7ia5np7ba10cp7ia5op6oa12p7ia"
    "5op6oa12p7ia5np7ba10cp7ia5mp7da10ep7ia5kp7ga10hp7ia5gp7na9bop7ia5cp8ga8hp8ia6mp8ga6hp9ia6gp9kfc2flp10ia7np24ia"
    "7dp16hp7ia8gp14lbp7ia9fp12mb2p7ia10clp9jbabp7ia12dimnpnlica3bp7ia24bp7ia24bp7ia24bp7ia24bp7ia24bp7ia24bp7ia24b"
    "p7ia24bp7ia24bp7ia24bp7ia25c7ba3a3lp6ja3cjmop2da3lp6ja2ip6da3lp6jaip7da3lp6jep8da3lp6jlp8da3lp6np9da3lp11ol2mo"
    "da3lp9kca9lp8ga11lp7ka12lp7da12lp7a13lp6na13lp6na13lp6na13lp6na13lp6na13lp6na13lp6na13lp6na13lp6na13lp6na13lp6"
    "na13lp6na13lp6na13lp6na13lp6na13lp6na10a9eilnoponmjfba14biop12jba11eop15ofa9fp19fa7cop20da6jp8nji2lp8la5bop7fa"
    "5clp7ca4dp7ia8mp3oljda4ep7ga8dgeba8dp7nba19bp8oiea18kp11mkheba12cop15mida10dnp17lca9bjp17ofa10bhlop15da13dgilo"
    "p10la18dhop7oa10ca9cop7ca3dfiknp2ga9kp7ca3np6nca8mp7a4ip7nea5bkp7la4bop8nljkmp9ea5gp21ja7ip19lba8gp17ia11cjop1"
    "1okca14bfjlnoponmjfba8a4hl7a11jp7a11jp7a11jp7a11jp7a11jp7a11jp7a7hp16fahp16fahp16fahp16fahp16fagm3op7nm4ea5jp7"
    "a11jp7a11jp7a11jp7a11jp7a11jp7a11jp7a11jp7a11jp7a11jp7a11jp7a11jp7a11jp7a11jp7ba10ip7da10hp7mebcea6ep12da5bop1"
    "1ga6hp11ja7lp10ma8ip9oa9chlnoponkhaa3lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10h"
    "p7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5lp6na10hp7ca5l"
    "p6na10hp7ca5lp6na10hp7ca5lp6oa10ip7ca5lp7ba9lp7ca5kp7ea8bop7ca5jp7ma8jp8ca5gp8kba4bip9ca5cp9ojh2jnp10ca6lp16jp"
    "7ca6ep15ncp7ca7jp14ecp7ca8kp12facp7ca9hop8nea2bp7ca10bglno2mkfa4bp7ca2bp8ba12mp7dakp7fa11cp7ma2ep7ka11gp7ha3op"
    "7ba10lp7ba3ip7fa9bp7la4dp7ka9gp7fa5mp7ba8lp6oa6gp7fa7bp7ja6bp7ka7gp7da7kp6oba6kp6na8ep7fa5bp7ha9op6ka5fp7ba9ip"
    "6oa5kp6la10dp7fa3bop6fa11mp6ka3fp6oa12gp6oa3jp6ja12bp7da2np6da13kp6habp6na14fp6lafp6ha15op5oajp6ba15jp6enp5la1"
    "6dp6kp6fa17mp11oa18hp11ja18bp11da19lp9na20fp9ha21op8ca10bp7na9ip6la9mp7eamp7ca8mp6oa8bp7oa2hp7ga7bp8da7ep7ka2d"
    "p7ja7ep8ha7ip7fa3np6na7ip8la7lp7ba3jp7ba6mp8oa7p7la4ep7fa5bp10da5ep7ha5op6ia5ep10ha5hp7ca5kp6ma5ip10ka5lp6na6g"
    "p7ba4mp4nlp4oa5op6ia6bp7ea3bp5kip5da3dp7ea7mp6ha3ep5gfp5ga3gp6oa8hp6la3ip5dbp5ka3kp6ka8dp6oa3lp4oa2np4na3np6fa"
    "9np6ca2op4la2jp5cabp7ba9jp6gadp5ha2fp5faep6la10ep6jahp5da2bp5jahp6ha11op5makp4oa4mp4makp6ca11kp6anp4ka4ip5anp5"
    "na12gp6ep5ga4ep5ep6ia12bp6lp5ba5op4lp6ea13mp10ma6kp10oa14hp10ia6gp10ka14dp10da6bp10fa15np8oa8mp9ba15jp8ja8hp8l"
    "a16ep8fa8dp8ga17op7ba9op7ca8acop7ca9kp7fa3hp7la8ep7la5mp7ea7np6oca5dp7na6ip7ha7ip7ha4cp7ma8bnp6oba3jp7da9ep7ha"
    "2cp7ia11kp6obakp6nba11bop6hcp7ea13gp6okp6ja15mp12oba15dp12fa17ip10la19op9ca18fp10ga17bop10oca16jp12ka15ep6nop6"
    "fa14np6ghp6oba12ip6na2np6ja11dp7ga2gp7ea10mp6na4np6nba8hp7ga4fp7ia7cop6ma6lp7da6lp7da6dp7ma5fp7ja8jp7ha3bop6ob"
    "a8bop7ca2jp7ha10gp7labp8ba12kp7eakp7fa11bp7na2ep7ka11fp7ia3np7ba10lp7ca3ip7fa9bp7la4cp7ka9gp7ga5mp6oba8lp6oba5"
    "gp7fa7bp7ja6bop6ka7gp7da7kp6oa7lp6na8ep7fa5bp7ha9np6ja5gp7ba9ip6oa5lp6ka10cp7ea3cp7fa11lp6ja3hp6oa12gp6na3lp6i"
    "a12bop6cabp7da13jp6faep6ma14ep6jajp6ga15np5nanp5oba15hp6dp6ka16cp6lp6ea17lp11na18fp11ha18bop10ca19jp9la20dp9fa"
    "21np7oa22jp7ja22lp7da21bop6ma22gp7ga16cfdbchp7na17ip12ga17mp11na17cp11oca17gp10oda18lp9jca19fjmno2nlica18a3ip2"
    "2ea6ip22ea6ip22ea6ip22ea6ip22ea6ip21nba6bc12fp7oca19bnp7fa20lp7ia20ip7la20gp7nba19dp7oda19cop7fa19bmp7ia20kp7l"
    "a20hp7nba19fp7oda19dop7fa19bnp7ia20lp7la20jp7nba19gp8fc13a6ep22la6np22la6op22la6op22la6op22la6op22la3";
static unsigned char P_MED[75602];
static const Fonte F_MED = {G_MED, 67, D_MED, P_MED, 75602, 52};
static const Glifo G_GRD[] = {
    {48,101,112,0,35,101,0}, {49,65,109,0,37,65,11312}, {50,94,111,0,35,94,18397}, {51,97,112,0,35,97,28831}, {52,101,109,0,37,101,39695}, {53,96,110,0,37,96,50704},
    {54,97,112,0,35,97,61264}, {55,87,109,0,37,87,72128}, {56,98,112,0,35,98,81611}, {57,97,114,0,34,97,92587}, {32,0,0,0,146,36,103645},
};
static const char D_GRD[] =
    "a41cehjlmn2opo2nmljhfca78cgkop19olhda71cinp27oida66flp33mga62fnp37nga58dmp41mea55jp45kba51dmp47nea49gp51ha47ip"
    "53ja45jp55ka43kp57la41jp59ka39hp61ia37fp63ga35cop64da34lp65nba32hp67ja31dp30oljihijlop30ea30lp27ojda9dinp27ma2"
    "9ep26oiba14hop26ga28mp25mca17blp25nba26gp25ja21ip25ha26np24ja23hp24oa25ep24ka25ip24ga24lp23nba26lp23ma23cp24da"
    "27cop23ea22ip23ia29gp23ka22np22oba30mp22oba20dp23ha31fp23fa20ip22oba32np22ka20np22ia33gp22oa19dp23da33bp23ea18"
    "gp22ma35kp22ia18kp22ha35fp22ma18op22da35bp23ba16cp22na37lp22ea16gp22ja37hp22ha16ip22ga37ep22ka16lp22ca37bp22na"
    "16np21oa39mp22a15bp22ma39kp22ca14dp22ja39hp22fa14fp22ha39fp22ha14hp22fa39dp22ja14ip22da39bp22ka14kp22ca40p22ma"
    "14lp22a41np21na14np21oa41mp21oa14op21oa41mp22ba13p22na41lp22ba13p22na41lp22ca13p22ma41kp22ca12bp22la41jp22da12"
    "bp22la41jp22da12cp22ka41ip22da12cp22ka41ip22ea12bp22ka41ip22da12bp22la41jp22da13p22la41jp22ca13p22la41jp22ca13"
    "p22ma41kp22ba13op21na41lp22ba13np21oa41mp22a14lp22a41np21na14kp22ba40p22ma14jp22da39bp22ka14hp22fa39dp22ja14gp"
    "22ha39fp22ia14ep22ja39hp22fa14bp22la39kp22da15op21oa39mp22ba15lp22ca38p22na16jp22fa37ep22la16gp22ja37hp22ia16d"
    "p22ma37lp22fa17op22ca35bp23ba17lp22ga35fp22na18hp22la35jp22ja18dp23ca33bop22fa19op22ha33gp23ba19jp22na33mp22la"
    "20ep23ga31fp23ga21op22na31mp23ba21jp23ha29gp23la22dp24ca27bop23fa23mp23ma27lp23na24fp24ja25ip24ha25op24ia23hp2"
    "5ba25hp25ja21ip25ja26bnp25mca17blp25oba27gp26ohba13bhop26ia29mp27ojda9diop27oba29ep31mkjijkmop30ga31jp67la32bn"
    "p65oba33dp65fa35hp63ja37jp61la39kp59mba39bmp57nba41blp55mba44jp53lba46ip51ja49enp47ofa51bkp45lca54fnp41nga58gn"
    "p37oha62gmp33nhba65djop27ojda71dhlop20lhda78cfhjlmno2po2nmljhfda41a29blp23na38fop24na36bjp26na35dnp27na34ip29n"
    "a32cmp30na31gop31na29bkp33na28eop34na26bjp36na25dnp37na24hp39na22cmp40na21gop41na19bkp43na18eop44na17jp46na16d"
    "p47na16dp47na16dp24n2p21na16dp23jbhp21na16dp21ofa2hp21na16dp20lba3hp21na16dp19ga5hp21na16dp17mca6hp21na16dp16i"
    "a8hp21na16dp14nea9hp21na16dp13kba10hp21na16dp11oga12hp21na16dp10lca13hp21na16dp9ha15hp21na16dp7nda16hp21na16dp"
    "6jba17hp21na16dp4ofa19hp21na16dp3lba20hp21na16dpoga22hp21na16dmca23hp21na16ba25hp21na42hp21na42hp21na42hp21na4"
    "2hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21n"
    "a42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp2"
    "1na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42h"
    "p21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na4"
    "2hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na42hp21na10a37dg"
    "ikln2o2po2n2ljigdba69bfjmp21mjfba62bglp29mhba57djop34kfa53dkp39mfa49bkp43nea46gop46kba42blp49oea40dnp52ia38eop"
    "54ka36ep57lba33ep59la32dop60ka30bnp62ha29lp64ea27gp65nba25bop66ia25kp32o2p34ca23cp28lhdba4bcfjnp28ka23kp25ohba"
    "13dkp27ca21cp25hba17cmp25ia21hp23oea21ip24oa21np22nca23fp24ea19dp23da25hp23ia19ip22ga27jp22na19mp21ma28bop22ba"
    "17bp22ea29hp22ea17ep21ma30bp22ga17gp21ha31lp21ja17ip21da31gp21ka17kp20oa32dp21la17mp20la32bp21ma17np20ka33p21m"
    "a17np20ia33op20la17op20ha33op20ka72p21ja71bp21ia71ep21ga71ip21ca71mp20oa71cp21la71ip21ha70bop21ca70ip21la70cp2"
    "2fa70lp21oa70gp22ha69dp22na69bnp22fa69lp22ma69jp23da68hp23ja68gp23nba67fp24da67fp24ha67fp24la67fp24nba66fp24oc"
    "a66fp25ea66gp25ga66gp25ia66hp25ka66ip25la66jp25la66kp25mba65kp25mba64blp25mba64bmp25mba64bmp25mba64cnp25mba64c"
    "np25mba64dop25mba64dop25lba64eop25ka65fp26ja65fp26ja65gp26ia65hp26ia65ip26ia65jp26ia65kp26ia65kp26ia64blp26ia6"
    "4bmp26ia64bmp26ia64cnp26ha64cnp26ha64dop26ha64dop26ha64eop26ha64ep27ha64fp27ha64gp28hg45ba17hp75ea16ip76ea16op"
    "76ea16op76ea16op76ea16op76ea16op76ea16op76ea16op76ea16op76ea16op76ea16op76ea16op76ea16op76ea16op76ea16op76ea16"
    "op76ea16op76ea7a39dgijln2o2po2n2ljigda73bfjmp21mjfba65bglp29lfa61ekp34nhba56fmp38ojca52dnp43kca48bjp46oha46enp"
    "49lca42bjp52oea40cnp55fa38dop57ga36dop59ga34cop61ea32bnp62oca31lp64ma30hp66ia28cp68ca27lp33onop32ka26ep28okhdb"
    "a5ceimp28ea25mp26lfa14cjp26ka24dp25mda18clp25ba23kp24ga22hp24ha22bp23oea24gp23ma22fp22oda26hp23ba21kp22ga28mp2"
    "2fa21np21ka29ep22ha20bp22ca30lp21ka20ep21la31gp21ma20gp21ga31cp21na20hp21da32op20oa20ip21ba32np20oa20fj20ia33l"
    "p20na75mp20ma75np20la75p21ja74dp21ga74jp21ca74op20na74hp21ja73cp22da72bmp21ka72bmp22da71cmp22ka71hp23nba68bhnp"
    "24da66dgkp26ga52ij9klmnop28ga53mp41fa54mp39nea55mp38jba56mp36mea58mp34kea60mp31mica62mp28mfba65mp28mheba64mp32"
    "mjfba60mp35ojea58mp38nga56mp40mea54mp42kba52mp43nda51mp44oea50mp46fa60bcdehknp30ea66bgmp27nba68dkp26la70enp25h"
    "a71jp24oa72ip24ga72ip23na73np23fa72dp23ja73kp22na73fp23ca73op22ga73kp22ja73jp22ka73hp22la73gp22ma14cd21ca36hp2"
    "2oa14lp21na36jp22oa14kp22a36lp22na14ip22da34bop22ma14hp22ia34fp23la14ep22oa34lp23ia14cp23ga32fp24fa15op22oca30"
    "bnp24ca15kp23mba29kp24na16fp24mba27kp25ja16bp25nca24blp26ea17jp26iba21fop26na18dp27nhba17fmp28ga19lp29lgda10bf"
    "iop29oba19dp33mk2jijklnp33ga21jp73ma22bop72ea23fp71ia25jp69la27lp67nba27bmp65nca29bnp63oca31bmp61mca34kp59lba3"
    "6hp57ha39dmp53mda42hop49oha45bjp47jba48cjop41oiba52bhmp37lgba57cimp31lhca63bfjmp22olieba71dfhjlmno2p2o2n2mkihf"
    "ca38a52ep28ba70bnp28ba70ip29ba69dp30ba69mp30ba68hp31ba67cop31ba67lp32ba66fp33ba65bop33ba65jp34ba64ep35ba64np35"
    "ba63hp36ba62cp37ba62lp37ba61gp38ba60bop38ba60kp39ba59ep40ba58bnp40ba58ip41ba57dp42ba57mp42ba56gp21kp21ba55cop2"
    "0jaop20ba55kp20obaop20ba54fp21fa2op20ba53bnp20la3op20ba53jp20oca3op20ba52dp21ha4op20ba52mp20ma5op20ba51hp21da5"
    "op20ba50cp21ja6op20ba50lp20nba6op20ba49gp21fa7op20ba48bop20ka8op20ba48jp20oca8op20ba47ep21ha9op20ba47np20ma10o"
    "p20ba46ip21da10op20ba45dp21ia11op20ba45mp20nba11op20ba44gp21ea12op20ba43cop20ka13op20ba43kp20oca13op20ba42fp21"
    "ga14op20ba41bnp20ma15op20ba41ip21da15op20ba40dp21ia16op20ba40mp20nba16op20ba39hp21ea17op20ba38cop20ka18op20ba3"
    "8lp20oba18op20ba37fp21ga19op20ba36bop20la20op20ba36jp21ca20op20ba35ep21ia21op20ba35np20na22op20ba34ip21ea22op2"
    "0ba33cp21ja23op20ba33lp20oba23op20ba32gp21fa24op20ba31bop20la25op20ba31kp21ca25op20ba30ep21ha26op20ba29bnp20ma"
    "27op20ba29ip21da27op20ba28dp21ja28op20ba28mp20oba28op20ba27hp21fa29op20ba26cop20oa30op20ba26jp86ka13jp86ka13jp"
    "86ka13jp86ka13jp86ka13jp86ka13jp86ka13jp86ka13jp86ka13jp86ka13jp86ka13jp86ka13jp86ka13jp86ka13jp86ka13jp86ka13"
    "jp86ka13jp86ka65gp21ba78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba"
    "78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba78gp21ba19a16bp66a29cp66a29ep66a29fp66a29gp66a29ip66a29jp66a29"
    "lp66a29mp66a29np66a29p67a28bp67a28cp67a28ep67a28fp67a28hp67a28ip67a28jp67a28lp19lh47a28mp19ga75op19fa75p20da74"
    "bp20ba74dp20a75ep19na75fp19ma75hp19ka75ip19ja75kp19ha75lp19ga75mp19ea75op19ca75p20ba74bp19oa75dp19na75ep19la75"
    "gp19ka75hp19ia13dgilmnopo2nmkigca46ip19ha9bgkop16okgba42kp19fa7dkop23kea40lp19da5dlp28mfa38np19ca3bjp32nea36op"
    "19a3dnp35kba34p19oa2fp38oea32cp19magp41ha31dp19lep43ja30ep65ka29gp66ja28hp67ga27jp68da26kp68nba25lp69la25np70h"
    "a24op31omlk2lnop31oba23p29lgca8bgkop28ja22cp26lfba15gnp27ca21dp24nfa20hop25ja21bgilnp18oha23cnp24oba25begjlop1"
    "1nca25blp24ha31behjmop4mba28lp23ma37cfhjba29bnp23ca71dop22ha72ip22la72bop21oa73hp22da72bp22fa73lp21ia73hp21ka7"
    "3dp21ma74p21na74op20na74np20oa74lp21a74lp20oa74mp20na74op20na74p21ma73cp21ka16hn21da34gp21ia16hp21ga34lp21fa16"
    "gp21ia34op21da16ep21ma33gp21oa17cp22da32np21la18op21ja31gp22ha18lp22da29bop22ca18hp22ma29lp22ma19cp23ja27jp23h"
    "a20np23ja25jp24ba20hp24kba21blp24ja21bop24ofa19fnp25ca22jp26mga15emp26ja23cop27ojgca7bfjop27oca24ip31onmlmnp32"
    "ga25bnp67ma27ep66oca28ip65fa30lp63ia31bmp61ja33bnp59ka35bmp57ka37blp55ia40hp52ofa42cmp49mca45hp47ha48cmp43kca5"
    "1elp39lda55ekop33ojca59bglp29kgba64bfjmp21mjfba72dgijln2o2p2on2lkigda38a42dfhkm2nop2on2ljigda75dhlp19olida68cj"
    "op26ojda63flp32mga59fnp36nga55dlp40nea52ip44jba48cmp46nda46fop49ha44hp52ka42ip54ka40jp56ka38jp58ja36gp60ja34ep"
    "62ga32cop62oda31mp64ma30hp66ha28dp67oca27mp28oljgfefghjmp29ja26gp27kfa11bgmp27ca24bnp25kca16enp25ia24hp24nea20"
    "ip24oba22bop23mba22fp24fa22hp23lba24fp23la22op22mba26ip23ba20fp22nba28lp22fa20mp22ea29dp22ja19dp22ja31lp21na19"
    "ip21oba31ep22ba18np21ia33op21da17dp22ca33im21ea17ip21ja74np21ca73cp21ma74gp21ha74jp21da74np20na74bp21ja74fp21f"
    "a18dfilmnop2onmkigda40ip21ca14bfkop16okgba36kp21a13elp24kea34mp20ma11fmp28mfa32p21ka9dnp32mda29cp21ia7bjp36jba"
    "27fp21fa6dnp38nda26gp21da5eop41ga25ip21ca4gp44ha24jp21ca3fp46ia23kp21ba2dop47ha22mp21a2cop49ea21np21a2lp50oca2"
    "0op20oafp52ma20p21nbop53ja19p21onp55ea18p38oljig2hjknp30ma17bp35ojea10dhmp28ga16bp33oiba15fnp26na16cp32kca19hp"
    "26fa15bp31ha22eop24ma15bp29ofa24cnp24da15p29ea26cop23ia15p28ha28ep23na15p27ka30hp23da14op25oba31np22ga14op25ia"
    "32gp22ka14mp24oba33np21na14lp24ia34hp22ba13jp24da34cp22ca13hp23oa36np21fa13gp23ja36jp21ga13ep23ha36hp21ha13cp2"
    "3fa36fp21ia14op22ea36ep21ia14mp22ca36dp21ja14jp22da36dp21ia14gp22ea36fp21ha14dp22ga36gp21ga14bp22ha36ip21fa15l"
    "p21la36lp21da15hp21oa35bp22ba15cp22ea34fp21oa17np21ja34kp21la17jp22ca32cp22ha17ep22ja32kp22ea18np22ca30dp22oa1"
    "9hp22mba28bmp22ka19bp23ka28kp23fa20kp23ha26hp23oa21dp24ia24ip24ia22kp24ka21bkp25ca22cp25nfa18fnp25ja24jp26mea1"
    "4emp27ca24bop27ojeba6bfjop28ia26fp31onlmnp32nba27kp67ea28bop65ja30ep64ma32gp62oca33ip60oda35jp58oda37ip56oda39"
    "hp54nca41fop51lba43cmp49ha47ip46mca49ckp42nga53emp38oha57dkp34mfa61bhlp28nida66bgknp20nkhca73begikmno2p2o2nmkj"
    "hfca37a5ip75la10ip75la10ip75la10ip75la10ip75la10ip75la10ip75la10ip75la10ip75la10ip75la10ip75la10ip75la10ip75la"
    "10ip75la10ip75la10ip75la10ip75la10ip75la10eh52mp22la63mp22fa62ep22na63mp22fa62fp22na63mp22fa62fp22ma63mp22fa62"
    "fp22ma63mp22fa62fp22ma63np22fa62fp22ma63np22fa62fp22ma63np22ea62gp22ma63np22ea62gp22ma63np22ea62gp22ma63np22ea"
    "62gp22la63np22ea62gp22la63np22ea62gp22la62bop22ea62hp22la62bop22da62hp22la62bop22da62hp22la62bop22da62hp22ka62"
    "bop22da62hp22ka62bop22da62ip22ka62bop22da62ip22ka62bop22da62ip22ka62bop22ca62ip22ka62bop22ca62ip22ka62bop22ca6"
    "2ip22ja62bop22ca62jp22ja62cp23ca62jp22ja62cp23ca62jp22ja62cp23ca62jp22ja62cp23ca62jp22ja62cp23ca62jp22ja62cp23"
    "ba62kp22ia62cp22oba62kp22ia62cp22oba62kp22ia62dp22oba62kp22ia62dp22oba62kp22ia62dp22oba62kp22ia62dp22oba62lp22"
    "ia62dp22oba62lp22ha62dp22oba62lp22ha62dp22oba62lp22ha62ep22oba62lp22ha62ep22oba62lp22ha62ep22oba62mp22ha62ep22"
    "oba62mp22ga62ep22na63mp22ga50a39dfhjlmno2p2on2mkiheba73beimp21nkgca67flp29nica61ciop34lfa57flp39niba52clp43oha"
    "50hp47mda46enp50iba43jp53nda40blp55ofa38bmp58ga36bmp60ga35mp62fa33jp63oda31gp65nba29cop66ja29kp68da27ep29mifed"
    "c2dehkop28ma27lp26ohba12ekp27ea25dp25oga17clp25la25jp24mca20hp25da24op23la23ep24ha23dp23mba24gp23ma23hp23ca26j"
    "p23ba22kp22ia27bop22ea22np21oba28hp22ha22p22ja29bp22ja21bp22ea30lp21ka21cp22a31hp21la21cp21na31fp21la21bp21ma3"
    "1dp21ka22p21ka31cp21ja22op20la31dp21ia22mp20ma31ep21ga22jp20oa31gp21da22fp21ca30jp20oa23bp21ha30op20ka24mp20ma"
    "29ep21ga24hp21ea28lp20oba24bop20ma27fp21ia26ip21ha25bnp21ca26cp22ga23bmp21ka28hp22fa21blp21oba29lp22ja19dnp22f"
    "a30cop22nfa15cjp23ka32fp24nhda9bfkp24mba33fp26okjighijmp26mba35gp59mba37eop56kba39clp54ga43hop50lda45bhop46lea"
    "49bglop40njea54bemp36jda56beinp36mhda52bhmp43okfa47djp49ngba42clp53oha40hp57mca36cmp60ha34eop62lba31fp65mba29f"
    "p67mba27fp28okgedcabcdfimp28nba25cop25ojda13bgmp26ka25mp24oiba18emp25ga23jp24mca22hp25da21ep24ja25dnp23na21mp2"
    "3ja27dop23ga19ep23ka29dop22na19mp22na31gp23ga17ep23ea32mp22na17jp22la33dp23da16np22ea34lp22ia15cp22oa35gp22ma1"
    "5hp22ja35cp23ba14kp22ga36np22fa14mp22ea36lp22ha14np22da36kp22ia14op22ca36jp22ka13bp23da36kp22la13cp23ea36lp22m"
    "a13bp23ga36np22la14p23ja35bp23ka14op22oa35gp23ja14lp23ea34lp23ga14ip23la33dp24da14fp24fa32mp24ba14bp24nba30gp2"
    "4la16lp24lba28ep25ga16gp25la27dop25ba16bop25mca24gop25ka18ip26oga21clp27da18bop27ngba16djp28ka20gp29ojgca9behl"
    "p29oca21mp32omlkj2klmp33ha22dop72la24fp71nba25ip69oda27jp67oea29jp65oea31ip63oda33fop60mca35dmp58ia39ip55nda41"
    "dlp51ohba44emp48iba48elp43oiba52cinp38lfa58dinp31olgba63bfjmp23nlhda72cfhjkmn2o2p2o2nmljigeba38a134begikln2o2p"
    "o2nmkjhfca73bfjmp20nkhca66bglp28mhca61cjop33lea57dlp38nga53ckp42mda50hp46kba46cmp48nea44fop51ha42hp54ka40jp56l"
    "ba37jp58mba35ip60la34hp62ja32ep64ha30bop65ea29lp66nba27fp34op33ja26bop28ojfdba3bdfjop28ea25ip27lea13ekp26na24b"
    "op25mea17emp25ga23ip25ia21hp24na22bop24ga23fp24ga21gp23oea25eop22na21lp23ga27fp23fa19cp23ja29jp22la19hp22ma31m"
    "p22ca18kp22ea31ep22ia18op21ma33lp21na17dp22ea33ep22da16gp21oa35np21ha16ip21ja35jp21la16kp21fa35ep22ba15mp21ba3"
    "5bp22fa15op20oa37np21ja15p21ma37mp21la14bp21la37kp21oa14bp21ka37jp22ca13cp21ka37kp22fa13bp21ma37lp22ia13bp21na"
    "37np22ka14p21oa37op22ma14op21ca35dp23na14mp21ha35ip24a14kp21la35mp24ba13ip21oba33cp25da13fp22ha33jp25fa13cp22o"
    "ba31cp26fa14np22ha31kp26ga14kp22oca29fp27ga14fp23mba27cop27ha14bop23ja26bnp28ia15kp24ja24cnp29ia15ep25lba21dop"
    "30ja16mp25mea19hop31ja16gp27kca15fnp33ia17np28lgba9dinp35ia17fp31mkjhgijlnp38ha18lp54omp21ha18cop53hfp21ga19ep"
    "52magp21ga20ip51dahp21fa21lp49ha2hp21ea21bnp47ja3ip21ca22cnp45la4jp21ba23cnp43lba4kp20oa25bmp41ja6lp20na27ip39"
    "ha7np20la28enp35mda8p21ja29bip33ha9cp21ha31cjp28oiba10fp21ea33cinp23nhba12hp21ca36eimp17nida15jp20oa40bfhjlno2"
    "ponmlkheba18mp20ma74cp21ia74gp21ea74lp21ba74op20ma74ep21ja74kp21ea73cp21oa18op21ea33jp21ja18mp21ia32cp22fa18jp"
    "21na32jp21oa19hp22ea30cp22ja19dp22ma30mp22da20op22fa28ip22ma21kp22oca26gp23fa21ep23mba24fp23oa23op23mba22gp24h"
    "a23ip24nda19bkp24na24cp26jba16gnp25fa25kp26ojda11chnp26ma26dp29okhgfef2hknp29ea27jp67ja28bop65nba29gp65ea31kp6"
    "3ia32bnp61ka34dop59mba35dop57nca37eop55nca39ep54nca41eop51mba43cmp49kba46ip47ga49enp43nda51bkp40oga55dlp37iba5"
    "8djop31oica62bhmp27lfa68bgknp19njfba74bfhjlmno2po2nmljgeba41";
static unsigned char P_GRD[103645];
static const Fonte F_GRD = {G_GRD, 11, D_GRD, P_GRD, 103645, 150};


static uint32_t *quadro;

static void fonte_abrir(const Fonte *f) {
    const char *p = f->rle;
    int i = 0;
    while (*p && i < f->total) {
        unsigned char v = (unsigned char)(*p++ - 'a');
        int n = 0;
        while (*p >= '0' && *p <= '9') n = n * 10 + (*p++ - '0');
        if (n == 0) n = 1;
        while (n-- > 0 && i < f->total) f->px[i++] = v;
    }
}

static uint32_t misturar_cor(uint32_t fundo, uint32_t cor, int a) {
    uint32_t s = 0;
    for (int k = 0; k < 24; k += 8) {
        int f = (int)((fundo >> k) & 255), c = (int)((cor >> k) & 255);
        s |= (uint32_t)(f + (c - f) * a / 15) << k;
    }
    return 0xff000000u | s;
}

static void retangulo(int x, int y, int l, int a, uint32_t cor) {
    for (int j = y < 0 ? 0 : y; j < y + a && j < TELA_A; j++) {
        uint32_t *p = quadro + j * TELA_L;
        for (int i = x < 0 ? 0 : x; i < x + l && i < TELA_L; i++) p[i] = 0xff000000u | cor;
    }
}

static const Glifo *glifo(const Fonte *f, int cp) {
    const Glifo *duvida = 0;
    for (int i = 0; i < f->n; i++) {
        if (f->g[i].cp == cp) return &f->g[i];
        if (f->g[i].cp == '?') duvida = &f->g[i];
    }
    return duvida;
}

/* Le uma letra em UTF-8 e avanca o ponteiro */
static int proxima_letra(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    int cp = s[0], n = 1;
    if (cp >= 0xF0 && s[1] && s[2] && s[3]) { cp = '?'; n = 4; }
    else if (cp >= 0xE0 && s[1] && s[2]) { cp = ((cp & 15) << 12) | ((s[1] & 63) << 6) | (s[2] & 63); n = 3; }
    else if (cp >= 0xC0 && s[1]) { cp = ((cp & 31) << 6) | (s[1] & 63); n = 2; }
    *p += n;
    return cp;
}

static int largura(const Fonte *f, const char *t) {
    int x = 0;
    while (*t) {
        const Glifo *g = glifo(f, proxima_letra(&t));
        if (g) x += g->avanco;
    }
    return x;
}

/* Escreve sobre um fundo de cor unica. Corta com "..." se passar de "max" pixels. */
static int texto(const Fonte *f, int x, int y, const char *t, uint32_t cor, uint32_t fundo, int max) {
    int ini = x, corta = max > 0 && largura(f, t) > max;
    if (corta) max -= largura(f, "...");
    while (*t) {
        const Glifo *g = glifo(f, proxima_letra(&t));
        if (!g) continue;
        if (corta && x + g->avanco - ini > max) {
            texto(f, x, y, "...", cor, fundo, 0);
            break;
        }
        for (int j = 0; j < g->a; j++) for (int i = 0; i < g->l; i++) {
            int a = f->px[g->pos + j * g->l + i];
            int px = x + g->x + i, py = y + g->y + j;
            if (a && px >= 0 && py >= 0 && px < TELA_L && py < TELA_A)
                quadro[py * TELA_L + px] = misturar_cor(fundo, cor, a);
        }
        x += g->avanco;
    }
    return x;
}

#define COR_FUNDO 0x0E1330
#define COR_PAINEL 0x18204A
#define COR_LINHA 0x2C3678
#define COR_AZUL 0x3D7BFF
#define COR_AMBAR 0xFFC933
#define COR_TEXTO 0xF2F4FF
#define COR_FRACO 0x99A3D1
#define COR_OK 0x3DDC97

static void tamanho_texto(long long b, char *s, size_t max) {
    if (b >= (1LL << 30)) snprintf(s, max, "%lld,%lld GB", b >> 30, ((b & ((1LL << 30) - 1)) * 10) >> 30);
    else snprintf(s, max, "%lld,%lld MB", b >> 20, ((b & ((1LL << 20) - 1)) * 10) >> 20);
}

typedef struct { char nome[244]; int permil; long long feito, total; int parado; } LinhaEnvio;

static void desenhar(uint32_t *destino) {
    static LinhaEnvio linhas[MAX_ENVIOS];
    char token[36], ip[24], t[400], codigo[8], de[24], aviso[200];
    int n = 0, celulares = 0, restam = 0;
    long h = agora();
    codigo[0] = de[0] = 0;

    travar(&T_ESTADO);
    memcpy(token, token_qr, sizeof(token));
    memcpy(aviso, ultimo_aviso, sizeof(aviso));
    IP eu = meu_ip;
    for (int i = 0; i < MAX_SESSOES; i++) if (sessoes[i].usado) celulares++;
    long maior = 0;
    for (int i = 0; i < MAX_PARES; i++) {
        if (pares[i].usado && pares[i].valido && pares[i].expira > h && pares[i].visto >= maior) {
            maior = pares[i].visto;
            memcpy(codigo, pares[i].codigo, sizeof(codigo));
            ip_texto(pares[i].ip, de, sizeof(de));
            restam = (int)(pares[i].expira - h);
        }
    }
    for (int i = 0; i < MAX_ENVIOS; i++) {
        Envio *e = &envios[i];
        if (!e->usado) continue;
        LinhaEnvio *l = &linhas[n++];
        memcpy(l->nome, e->nome, sizeof(l->nome));
        l->permil = (int)((long long)e->recebidos * 1000 / e->blocos);
        l->feito = (long long)e->recebidos * BLOCO;
        if (l->feito > e->tamanho) l->feito = e->tamanho;
        l->total = e->tamanho;
        l->parado = h - e->visto > 5;
    }
    soltar(&T_ESTADO);
    ip_texto(eu, ip, sizeof(ip));

    quadro = destino;
    retangulo(0, 0, TELA_L, TELA_A, COR_FUNDO);
    retangulo(0, 0, TELA_L, 8, COR_AZUL);
    int x = texto(&F_MED, 100, 60, "Fast PS4", COR_TEXTO, COR_FUNDO, 0);
    texto(&F_PEQ, x + 24, 82, "v" VERSAO, COR_FRACO, COR_FUNDO, 0);
    if (celulares) snprintf(t, sizeof(t), "%d %s", celulares, celulares == 1 ? "celular conectado" : "celulares conectados");
    else snprintf(t, sizeof(t), "Nenhum celular conectado");
    texto(&F_PEQ, 1820 - largura(&F_PEQ, t), 82, t, celulares ? COR_OK : COR_FRACO, COR_FUNDO, 0);

    /* painel da esquerda: QR code */
    retangulo(100, 160, 700, 800, COR_PAINEL);
    if (eu) {
        snprintf(t, sizeof(t), "fastps4://pair?ip=%s&port=%d&token=%s", ip, PORTA, token);
        if (qr_gerar(t)) {
            const int m = 13, lado = QR_LADO * m, margem = 4 * m;
            int qx = 100 + (700 - lado) / 2, qy = 160 + 44 + margem;
            retangulo(qx - margem, qy - margem, lado + 2 * margem, lado + 2 * margem, 0xFFFFFF);
            for (int l = 0; l < QR_LADO; l++) for (int c = 0; c < QR_LADO; c++)
                if (qr[l][c]) retangulo(qx + c * m, qy + l * m, m, m, 0x000000);
        }
        const char *a = "No app do celular, toque em Ler QR code";
        texto(&F_PEQ, 100 + (700 - largura(&F_PEQ, a)) / 2, 772, a, COR_TEXTO, COR_PAINEL, 0);
        a = "ou digite este IP:";
        texto(&F_PEQ, 100 + (700 - largura(&F_PEQ, a)) / 2, 814, a, COR_FRACO, COR_PAINEL, 0);
        texto(&F_MED, 100 + (700 - largura(&F_MED, ip)) / 2, 862, ip, COR_AMBAR, COR_PAINEL, 0);
    } else {
        texto(&F_MED, 150, 480, "Sem rede", COR_AMBAR, COR_PAINEL, 0);
        texto(&F_PEQ, 150, 560, "Conecte o PS4 ao Wi-Fi ou ao cabo.", COR_TEXTO, COR_PAINEL, 0);
    }

    /* painel da direita: codigo do pareamento ou envios */
    retangulo(840, 160, 980, 800, COR_PAINEL);
    if (codigo[0]) {
        texto(&F_MED, 900, 210, "Digite no celular", COR_TEXTO, COR_PAINEL, 0);
        for (int i = 0; i < 4; i++) {
            char d[2] = {codigo[i], 0};
            retangulo(900 + i * 210, 330, 180, 250, COR_FUNDO);
            texto(&F_GRD, 900 + i * 210 + (180 - largura(&F_GRD, d)) / 2, 360, d, COR_AMBAR, COR_FUNDO, 0);
        }
        snprintf(t, sizeof(t), "Pedido por %s. Vale por mais %d segundos.", de, restam);
        texto(&F_PEQ, 900, 630, t, COR_FRACO, COR_PAINEL, 860);
        texto(&F_PEQ, 900, 680, "Não foi você? Ignore: sem o código ninguém conecta.", COR_FRACO, COR_PAINEL, 860);
    } else if (n) {
        texto(&F_MED, 900, 210, "Envios", COR_TEXTO, COR_PAINEL, 0);
        int y = 310;
        for (int i = 0; i < n && i < 5; i++) {
            char a[32], b[32];
            texto(&F_PEQ, 900, y, linhas[i].nome, COR_TEXTO, COR_PAINEL, 860);
            retangulo(900, y + 48, 860, 14, COR_FUNDO);
            retangulo(900, y + 48, 860 * linhas[i].permil / 1000, 14, linhas[i].parado ? COR_FRACO : COR_AZUL);
            tamanho_texto(linhas[i].feito, a, sizeof(a));
            tamanho_texto(linhas[i].total, b, sizeof(b));
            snprintf(t, sizeof(t), "%d%%  ·  %s de %s%s", linhas[i].permil / 10, a, b, linhas[i].parado ? "  ·  pausado" : "");
            texto(&F_PEQ, 900, y + 72, t, COR_FRACO, COR_PAINEL, 860);
            y += 128;
        }
    } else {
        texto(&F_MED, 900, 210, "Pronto para receber", COR_TEXTO, COR_PAINEL, 0);
        texto(&F_PEQ, 900, 310, "1. Abra o Fast PS4 no celular, na mesma rede.", COR_TEXTO, COR_PAINEL, 860);
        texto(&F_PEQ, 900, 364, "2. Leia o QR code ou digite o IP.", COR_TEXTO, COR_PAINEL, 860);
        texto(&F_PEQ, 900, 418, "3. Digite no celular os 4 números que vão aparecer aqui.", COR_TEXTO, COR_PAINEL, 860);
        texto(&F_PEQ, 900, 500, "O envio continua se você voltar ao menu do PS4.", COR_FRACO, COR_PAINEL, 860);
    }
    if (aviso[0]) texto(&F_PEQ, 100, 996, aviso, COR_FRACO, COR_FUNDO, 1720);
}

static void abrir_fontes(void) {
    fonte_abrir(&F_PEQ);
    fonte_abrir(&F_MED);
    fonte_abrir(&F_GRD);
}
#endif

#ifdef COM_TELA
static uint32_t *quadros[2];
static int video = -1;

/* Se qualquer passo falhar, o app segue funcionando so com as notificacoes */
static int iniciar_tela(void) {
    const size_t cada = 0x800000, tudo = cada * 2, alinhar = 0x200000;
    off_t fisico = 0;
    void *mem = 0;
    video = sceVideoOutOpen(0xFF, 0, 0, 0);
    if (video < 0) return 0;
    if (sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), tudo, alinhar, 3, &fisico) < 0) return 0;
    if (sceKernelMapDirectMemory(&mem, tudo, 0x33, 0, fisico, alinhar) < 0) return 0;
    quadros[0] = (uint32_t *)mem;
    quadros[1] = (uint32_t *)((char *)mem + cada);
    uint64_t atributo[16];
    memset(atributo, 0, sizeof(atributo));
    sceVideoOutSetBufferAttribute(atributo, 0x80000000u, 1, 0, TELA_L, TELA_A, TELA_L);
    void *lista[2] = {quadros[0], quadros[1]};
    if (sceVideoOutRegisterBuffers(video, 0, lista, 2, atributo) != 0) return 0;
    sceVideoOutSetFlipRate(video, 0);
    return 1;
}

static void *thread_tela(void *nada) {
    (void)nada;
    if (!iniciar_tela()) return 0;
    abrir_fontes();
    tela_ativa = 1;
    int qual = 0, parado = 0;
    int64_t quantos = 0;
    for (;;) {
        int precisa = 0;
        travar(&T_ESTADO);
        if (tela_mudou || quantos < 3) precisa = 1;
        tela_mudou = 0;
        for (int i = 0; i < MAX_ENVIOS; i++) if (envios[i].usado && agora() - envios[i].visto < 10) precisa = 1;
        for (int i = 0; i < MAX_PARES; i++) if (pares[i].usado && pares[i].valido) precisa = 1;
        soltar(&T_ESTADO);
        if (precisa || ++parado > 20) {
            parado = 0;
            desenhar(quadros[qual]);
            sceVideoOutSubmitFlip(video, qual, 1, quantos++);
            qual ^= 1;
        }
        usleep(1000000);
    }
    return 0;
}
#endif

/* ------------------------------------------------------------ servidor */

static void ajustar_conexao(int s) {
    int tamanhos[3] = {524288, 262144, 131072};
    for (int k = 0; k < 3; k++) if (setsockopt(s, SO_NIVEL, SO_RECBUF, &tamanhos[k], sizeof(int)) == 0) break;
    int envio = 65536, sim = 1;
    setsockopt(s, SO_NIVEL, SO_ENVBUF, &envio, sizeof(int));
    setsockopt(s, 6, 1, &sim, sizeof(sim)); /* TCP_NODELAY: responde sem esperar */
#ifndef TESTE_LINUX
    setsockopt(s, SO_NIVEL, SO_SEM_SINAL, &sim, sizeof(sim)); /* celular que cai nao derruba o app */
#endif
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
    "<p>O servidor est&aacute; ativo no seu PS4 (vers&atilde;o " VERSAO ").</p>"
    "<p class=\"ok\">Conex&atilde;o funcionando</p>"
    "</body></html>";

static void tratar(Conexao *x) {
    const char *c = x->caminho;
    int post = strcmp(x->metodo, "POST") == 0;
    int put = strcmp(x->metodo, "PUT") == 0;
    travar(&T_ESTADO);
    misturar_acaso(&x->ip, sizeof(x->ip));
    soltar(&T_ESTADO);

    if (rota(c, "/ping")) {
        if (!ler_corpo(x, 0, 10)) return;
        char corpo[200];
        snprintf(corpo, sizeof(corpo),
                 "{\"app\":\"Fast PS4\",\"ok\":true,\"version\":\"" VERSAO "\",\"api\":%d,\"conns\":%d,"
                 "\"install\":true,\"space\":true,\"qr\":%s}", API, total_buffers, tela_ativa ? "true" : "false");
        enviar_json(x, 200, corpo);
        return;
    }
    if (!post && !put) {
        if (!ler_corpo(x, 0, 10)) return;
        if (rota(c, "/")) enviar(x, 200, "text/html; charset=utf-8", PAGINA);
        else erro_json(x, 404, "nao_existe");
        return;
    }
    /* sem pareamento so da para pedir e confirmar o codigo, com pedidos pequenos */
    if (post && (rota(c, "/pair") || rota(c, "/confirm"))) {
        if (x->na_mao + x->resta > 1024) erro_json(x, 413, "grande_demais");
        else if (!ler_json(x)) return;
        else if (rota(c, "/pair")) rota_pair(x);
        else rota_confirm(x);
        return;
    }
    Sessao *s = sessao_de(x);
    if (!s) {
        erro_json(x, 403, "nao_autorizado");
        return;
    }
    if (put && rota(c, "/upload/chunk")) {
        rota_upload_chunk(x);
        return;
    }
    if (rota(c, "/speedtest")) {
        if (ler_corpo(x, 0, 90)) enviar_json(x, 200, "{\"ok\":true}");
        return;
    }
    if (x->na_mao + x->resta > 12000) {
        erro_json(x, 413, "grande_demais");
        return;
    }
    if (!ler_json(x)) {
        x->manter = 0;
        return;
    }
    if (rota(c, "/upload/init")) rota_upload_init(x);
    else if (rota(c, "/upload/check")) rota_upload_check(x);
    else if (rota(c, "/upload/finish")) rota_upload_finish(x);
    else if (rota(c, "/upload/cancel")) rota_upload_cancel(x);
    else if (rota(c, "/list")) rota_list(x);
    else if (rota(c, "/mkdir")) rota_mkdir(x);
    else if (rota(c, "/install")) rota_install(x);
    else if (rota(c, "/space")) rota_space(x);
    else if (rota(c, "/disconnect")) rota_disconnect(x, s);
    else erro_json(x, 404, "nao_existe");
}

/* Cada thread espera uma conexao, atende os pedidos dela ate o celular fechar e volta a esperar */
static void *thread_conexao(void *arg) {
    Conexao *x = (Conexao *)arg;
    for (;;) {
        unsigned char de[128];
        socklen_t tam = sizeof(de);
        memset(de, 0, sizeof(de));
        int c = accept(servidor, (struct sockaddr *)de, &tam);
        if (c < 0) {
            usleep(300000);
            continue;
        }
        IP ip = ((IP)de[4] << 24) | ((IP)de[5] << 16) | ((IP)de[6] << 8) | de[7];
        int iguais_ip = 0;
        travar(&T_ESTADO);
        for (int i = 0; i < MAX_CONEXOES; i++) if (conexoes[i].fd >= 0 && conexoes[i].ip == ip) iguais_ip++;
        if (iguais_ip < MAX_CONEXOES_IP) {
            x->fd = c;
            x->ip = ip;
        }
        soltar(&T_ESTADO);
        if (iguais_ip >= MAX_CONEXOES_IP) { /* um aparelho sozinho nao ocupa todas as vagas */
            close(c);
            usleep(50000);
            continue;
        }
        Tempo tv;
        tv.tv_sec = 10;
        tv.tv_usec = 0;
        setsockopt(c, SO_NIVEL, SO_RECEB_TEMPO, &tv, sizeof(tv));
        setsockopt(c, SO_NIVEL, SO_ENVIO_TEMPO, &tv, sizeof(tv));
        ajustar_conexao(c);
        for (;;) {
            int r = ler_cabecalho(x);
            if (r == 0) break;
            if (r < 0) {
                x->manter = 0;
                x->resta = 0;
                erro_json(x, 400, "pedido_invalido");
                break;
            }
            tratar(x);
            if (!x->manter) {
                /* le o resto do pedido por ate 3 s, senao o celular perde a resposta de erro */
                if (x->resta > 0) {
                    shutdown(c, 1);
                    x->na_mao = 0;
                    ler_corpo(x, 0, 3);
                }
                break;
            }
        }
        travar(&T_ESTADO);
        x->fd = -1;
        soltar(&T_ESTADO);
        close(c);
    }
    return 0;
}

/* Descobre o IP do proprio PS4: "conecta" um socket UDP (nao envia nada) e ve de onde sairia */
static IP descobrir_ip(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return 0;
    unsigned char a[128];
    memset(a, 0, sizeof(a));
    preparar_endereco(a, 53);
    a[4] = 192; a[5] = 0; a[6] = 2; a[7] = 1; /* endereco reservado para exemplos */
    IP ip = 0;
    if (connect(s, (struct sockaddr *)a, 16) == 0) {
        socklen_t tam = sizeof(a);
        memset(a, 0, sizeof(a));
        if (getsockname(s, (struct sockaddr *)a, &tam) == 0)
            ip = ((IP)a[4] << 24) | ((IP)a[5] << 16) | ((IP)a[6] << 8) | a[7];
    }
    close(s);
    return ip;
}

/* Tarefas de fundo: guardar o progresso dos envios, vencer codigos e sessoes, ver se o IP mudou */
static void zelar(int volta) {
    long t = agora();
    travar(&T_OPER);
    for (int i = 0; i < MAX_ENVIOS; i++) {
        travar(&T_ESTADO);
        int precisa = envios[i].usado && envios[i].sujo && (t - envios[i].salvo >= 10 || t - envios[i].visto >= 2);
        soltar(&T_ESTADO);
        if (precisa) salvar_info(&envios[i]);
    }
    soltar(&T_OPER);
    travar(&T_ESTADO);
    for (int i = 0; i < MAX_PARES; i++) {
        if (pares[i].usado && pares[i].valido && t > pares[i].expira) {
            pares[i].valido = 0;
            tela_mudou = 1;
        }
    }
    for (int i = 0; i < MAX_SESSOES; i++) {
        if (sessoes[i].usado && t - sessoes[i].visto > 12 * 3600) {
            sessoes[i].usado = 0;
            tela_mudou = 1;
        }
    }
    soltar(&T_ESTADO);
    if (volta % 10 == 0) {
        IP ip = descobrir_ip();
        travar(&T_ESTADO);
        if (ip != meu_ip) {
            meu_ip = ip;
            tela_mudou = 1;
        }
        soltar(&T_ESTADO);
    }
}

static void parar_com_erro(const char *etapa, int codigo) {
    char msg[128];
    snprintf(msg, sizeof(msg), "Fast PS4: ERRO %s (%d)", etapa, codigo);
    avisar(msg);
    for (;;) sleep(5);
}

int main(void) {
    char msg[128];
#ifdef TESTE_LINUX
    signal(SIGPIPE, SIG_IGN);
#endif
    trava_criar(&T_OPER);
    trava_criar(&T_DISCO);
    trava_criar(&T_SISTEMA);
    trava_criar(&T_ESTADO);
    for (int i = 0; i < MAX_CONEXOES; i++) conexoes[i].fd = -1;

    /* memoria para receber blocos ao mesmo tempo; se faltar, usa menos conexoes */
    buffers[0] = buffer0;
    total_buffers = 1;
    while (total_buffers < MAX_BUFFERS) {
        unsigned char *m = (unsigned char *)malloc(BLOCO);
        if (!m) break;
        buffers[total_buffers++] = m;
    }
    for (int i = 0; i < total_buffers; i++) buffer_livre[i] = 1;

    iniciar_acaso();
    sortear_token();
    meu_ip = descobrir_ip();

    servidor = socket(AF_INET, SOCK_STREAM, 0);
    if (servidor < 0) parar_com_erro("ao criar socket", servidor);
    int sim = 1;
    setsockopt(servidor, SO_NIVEL, SO_REUSO, &sim, sizeof(sim));
    ajustar_conexao(servidor);
    unsigned char addr[16];
    preparar_endereco(addr, PORTA);
    int r = bind(servidor, (struct sockaddr *)addr, 16);
    if (r < 0) parar_com_erro("no bind", r);
    r = listen(servidor, 32);
    if (r < 0) parar_com_erro("no listen", r);

    int threads = 0;
    for (int i = 0; i < MAX_CONEXOES; i++) if (nova_thread(thread_conexao, &conexoes[i]) == 0) threads++;
    if (threads == 0) parar_com_erro("ao criar as conexoes", 0);
#ifdef COM_TELA
    nova_thread(thread_tela, 0);
#endif
    char ip[24];
    ip_texto(meu_ip, ip, sizeof(ip));
    snprintf(msg, sizeof(msg), "Fast PS4 v" VERSAO " pronto. IP: %s", meu_ip ? ip : "sem rede");
    avisar(msg);

    for (int volta = 1;; volta++) {
        zelar(volta);
        sleep(1);
    }
    return 0;
}
