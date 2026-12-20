/*
 * Fast PS4 - etapa 1 (teste)
 * Abre um servidor HTTP simples na porta 9090. Para testar, abra no navegador
 * do celular: http://IP-DO-PS4:9090
 *
 * Os valores de endereco/opcoes usam o formato do FreeBSD (que e o do PS4),
 * montados byte a byte para nao depender dos cabecalhos da biblioteca.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#define PORTA 9090
#define FB_SOL_SOCKET 0xffff
#define FB_SO_REUSEADDR 0x0004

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
    "<p class=\"ok\">Conex&atilde;o funcionando (porta 9090)</p>"
    "</body></html>";

static const char PING[] = "{\"app\":\"Fast PS4\",\"ok\":true}";

static void responder(int c, const char *tipo, const char *corpo) {
    char cab[256];
    int n = snprintf(cab, sizeof(cab),
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
        "Connection: close\r\n\r\n", tipo, (int)strlen(corpo));
    if (n > 0) write(c, cab, (size_t)n);
    write(c, corpo, strlen(corpo));
}

int main(void) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        printf("[FastPS4] falha ao criar socket\n");
        for (;;) sleep(5);
    }

    int sim = 1;
    setsockopt(srv, FB_SOL_SOCKET, FB_SO_REUSEADDR, &sim, sizeof(sim));

    /* sockaddr_in no formato FreeBSD: [0]=tamanho [1]=familia [2..3]=porta [4..7]=IP */
    unsigned char addr[16];
    memset(addr, 0, sizeof(addr));
    addr[0] = 16;
    addr[1] = 2; /* AF_INET */
    addr[2] = (unsigned char)((PORTA >> 8) & 0xff);
    addr[3] = (unsigned char)(PORTA & 0xff);

    if (bind(srv, (struct sockaddr *)addr, 16) < 0) {
        printf("[FastPS4] falha no bind\n");
        for (;;) sleep(5);
    }
    listen(srv, 8);
    printf("[FastPS4] servidor ativo na porta %d\n", PORTA);

    for (;;) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) {
            sleep(1);
            continue;
        }
        char req[1024];
        ssize_t n = read(c, req, sizeof(req) - 1);
        if (n > 0) {
            req[n] = 0;
            if (strncmp(req, "GET /ping", 9) == 0) {
                responder(c, "application/json", PING);
            } else {
                responder(c, "text/html; charset=utf-8", PAGINA);
            }
        }
        close(c);
    }
    return 0;
}
