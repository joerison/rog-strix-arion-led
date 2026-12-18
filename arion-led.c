/*
 * arion-led: controla o LED do gabinete de SSD ASUS ROG Strix Arion no macOS.
 *
 * O LED é de um controlador ENE, comandado por um comando SCSI de fabricante
 * (0xEC 0x41 0x53 + registrador). O macOS não deixa mandar SCSI para um disco
 * USB, então o programa tira o gabinete do driver de disco (libusb, como root),
 * fala SCSI direto na USB pelo protocolo UAS e devolve o gabinete ao sistema.
 * O macOS só entrega a interface USB do disco a programa iniciado pelo Terminal.
 * Protocolo: OpenRGB, Controllers/ENESMBusController (interface ROGArion).
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <libusb.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/wait.h>
#include <unistd.h>

#define ARION_VID 0x0b05
#define ARION_PID 0x1932
#define NUM_LEDS 4

#define ENE_REG_DIRECT 0x8020
#define ENE_REG_MODE 0x8021
#define ENE_REG_SPEED 0x8022
#define ENE_REG_DIRECTION 0x8023
#define ENE_REG_APPLY 0x80A0
#define ENE_REG_COLORS_EFFECT 0x8160
#define ENE_APPLY 0x01
#define ENE_SAVE 0xAA

#define MAX_DISKS 8
#define MAX_MOUNTS 16
#define USB_TIMEOUT_MS 5000

extern char **environ;

static bool verbose = false;

struct effect {
    const char *name;
    uint8_t mode;
    bool uses_color;
    const char *label;
};

static const struct effect effects[] = {
    {"respirar", 2, true, "a cor acende e apaga devagar"},
    {"piscar", 3, true, "a cor pisca"},
    {"ciclo", 4, false, "passa por todas as cores"},
    {"arco-iris", 5, false, "arco-íris correndo pelos LEDs"},
    {"ciclo-respirar", 6, false, "acende e apaga trocando de cor"},
    {"perseguir-suave", 7, true, "a cor corre pelos LEDs com rastro"},
    {"ciclo-perseguir-suave", 8, false, "corre com rastro trocando de cor"},
    {"perseguir", 9, true, "a cor corre pelos LEDs"},
    {"ciclo-perseguir", 10, false, "corre trocando de cor"},
    {"onda", 11, false, "onda de cores"},
    {"pulso", 12, false, "pulso de arco-íris"},
    {"cintilar", 13, false, "cintila em pontos aleatórios"},
};
#define NUM_EFFECTS (sizeof(effects) / sizeof(effects[0]))

struct scan {
    int devices;
    char disks[MAX_DISKS][32];
    int ndisks;
    char mounts[MAX_MOUNTS][MAXPATHLEN];
    int nmounts;
};

struct request {
    uint8_t mode;
    uint8_t speed;
    bool has_colors;
    uint8_t colors[NUM_LEDS][3];
    bool save;
};

/* ---------- Gabinete e volumes vistos pelo macOS ---------- */

static void add_number(CFMutableDictionaryRef dict, CFStringRef key, int value)
{
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &value);
    CFDictionarySetValue(dict, key, number);
    CFRelease(number);
}

static void scan_arion(struct scan *s)
{
    memset(s, 0, sizeof(*s));

    CFMutableDictionaryRef match = IOServiceMatching("IOUSBHostDevice");
    add_number(match, CFSTR("idVendor"), ARION_VID);
    add_number(match, CFSTR("idProduct"), ARION_PID);

    io_iterator_t devices;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &devices) != KERN_SUCCESS)
        return;

    io_service_t device;
    while ((device = IOIteratorNext(devices))) {
        s->devices++;
        io_iterator_t children;
        if (IORegistryEntryCreateIterator(device, kIOServicePlane, kIORegistryIterateRecursively,
                                          &children) == KERN_SUCCESS) {
            io_registry_entry_t child;
            while ((child = IOIteratorNext(children))) {
                if (IOObjectConformsTo(child, "IOMedia")) {
                    CFTypeRef whole = IORegistryEntryCreateCFProperty(child, CFSTR("Whole"), NULL, 0);
                    CFTypeRef bsd = IORegistryEntryCreateCFProperty(child, CFSTR("BSD Name"), NULL, 0);
                    if (whole == kCFBooleanTrue && bsd && s->ndisks < MAX_DISKS)
                        CFStringGetCString(bsd, s->disks[s->ndisks++], sizeof(s->disks[0]),
                                           kCFStringEncodingUTF8);
                    if (whole)
                        CFRelease(whole);
                    if (bsd)
                        CFRelease(bsd);
                }
                IOObjectRelease(child);
            }
            IOObjectRelease(children);
        }
        IOObjectRelease(device);
    }
    IOObjectRelease(devices);

    struct statfs *mounted;
    int count = getmntinfo(&mounted, MNT_NOWAIT);
    for (int i = 0; i < count; i++) {
        if (strncmp(mounted[i].f_mntfromname, "/dev/", 5) != 0)
            continue;
        const char *name = mounted[i].f_mntfromname + 5;
        for (int d = 0; d < s->ndisks; d++) {
            size_t len = strlen(s->disks[d]);
            bool same_disk = strncmp(name, s->disks[d], len) == 0 && (name[len] == '\0' || name[len] == 's');
            if (same_disk && s->nmounts < MAX_MOUNTS)
                strlcpy(s->mounts[s->nmounts++], mounted[i].f_mntonname, MAXPATHLEN);
        }
    }
}

static int eject_disk(const char *disk)
{
    char path[64];
    snprintf(path, sizeof(path), "/dev/%s", disk);
    char *argv[] = {"diskutil", "eject", path, NULL};
    pid_t pid;
    if (posix_spawn(&pid, "/usr/sbin/diskutil", NULL, NULL, argv, environ) != 0)
        return -1;
    int status;
    if (waitpid(pid, &status, 0) < 0)
        return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

/* ---------- Transporte SCSI pela USB (UAS) ---------- */

struct transport {
    libusb_context *ctx;
    libusb_device_handle *handle;
    int uas_alt;
    uint8_t uas_command;
    uint8_t uas_status;
    uint8_t uas_in;
    uint8_t uas_out;
    bool streams;
};

/* No UAS, a etiqueta do comando tem que ser igual ao número do stream usado nos dados e no status. */
#define UAS_STREAM 1

struct pending {
    int done;
    enum libusb_transfer_status status;
    int actual;
};

static void LIBUSB_CALL transfer_done(struct libusb_transfer *transfer)
{
    struct pending *p = transfer->user_data;
    p->status = transfer->status;
    p->actual = transfer->actual_length;
    p->done = 1;
}

static struct libusb_transfer *submit_stream(struct transport *t, uint8_t ep, uint8_t *buf, int len, struct pending *p)
{
    struct libusb_transfer *transfer = libusb_alloc_transfer(0);
    if (!transfer)
        return NULL;
    libusb_fill_bulk_stream_transfer(transfer, t->handle, ep, UAS_STREAM, buf, len, transfer_done, p,
                                     USB_TIMEOUT_MS);
    if (libusb_submit_transfer(transfer) != 0) {
        libusb_free_transfer(transfer);
        return NULL;
    }
    return transfer;
}

static void finish_stream(struct transport *t, struct libusb_transfer *transfer, struct pending *p, bool cancel)
{
    if (!transfer)
        return;
    if (cancel && !p->done)
        libusb_cancel_transfer(transfer);
    while (!p->done)
        libusb_handle_events_completed(t->ctx, &p->done);
    libusb_free_transfer(transfer);
}

static void print_sense(const uint8_t *sense, int len)
{
    if (len < 14)
        return;
    bool descriptor_format = (sense[0] & 0x7f) >= 0x72;
    fprintf(stderr, "  Motivo informado pelo gabinete: sense key %x, asc %02x, ascq %02x\n",
            (descriptor_format ? sense[1] : sense[2]) & 0x0f, descriptor_format ? sense[2] : sense[12],
            descriptor_format ? sense[3] : sense[13]);
}

/* Os comandos SCSI devolvem 0 (aceito), 1 (recusado pelo gabinete) ou -1 (falha na USB). */
static int scsi(struct transport *t, const uint8_t *cdb, uint8_t cdb_len, bool data_in, uint8_t *data,
                uint32_t data_len)
{
    uint8_t iu[32] = {0};
    uint8_t status_buf[1024];
    uint8_t data_buf[1024];
    struct pending status_p = {0}, data_p = {0};
    struct libusb_transfer *status_x, *data_x = NULL;
    int done = 0;

    if (data_len > sizeof(data_buf) || cdb_len > 16)
        return -1;
    iu[0] = 0x01;
    iu[3] = UAS_STREAM;
    memcpy(iu + 16, cdb, cdb_len);
    if (!data_in && data_len > 0)
        memcpy(data_buf, data, data_len);

    /* O status e os dados ficam à espera antes do comando, como faz o driver uas do Linux. */
    status_x = submit_stream(t, t->uas_status, status_buf, sizeof(status_buf), &status_p);
    if (!status_x) {
        fprintf(stderr, "Falha ao preparar a leitura do status do comando.\n");
        return -1;
    }
    if (data_len > 0) {
        data_x = submit_stream(t, data_in ? t->uas_in : t->uas_out, data_buf,
                               data_in ? (int)sizeof(data_buf) : (int)data_len, &data_p);
        if (!data_x) {
            fprintf(stderr, "Falha ao preparar a etapa de dados do comando.\n");
            finish_stream(t, status_x, &status_p, true);
            return -1;
        }
    }

    int rc = libusb_bulk_transfer(t->handle, t->uas_command, iu, sizeof(iu), &done, USB_TIMEOUT_MS);
    if (rc != 0) {
        fprintf(stderr, "Falha ao enviar o comando pela USB: %s\n", libusb_error_name(rc));
        finish_stream(t, status_x, &status_p, true);
        finish_stream(t, data_x, &data_p, true);
        return -1;
    }

    finish_stream(t, status_x, &status_p, false);
    finish_stream(t, data_x, &data_p, true);

    if (verbose)
        fprintf(stderr, "  cdb %02x %02x %02x %02x %02x: status usb %d (%d bytes), dados usb %d (%d bytes), iu %02x, scsi %02x\n",
                cdb[0], cdb[1], cdb[2], cdb[3], cdb[4], status_p.status, status_p.actual, data_p.status,
                data_p.actual, status_buf[0], status_buf[6]);

    if (status_p.status != LIBUSB_TRANSFER_COMPLETED || status_p.actual < 8) {
        fprintf(stderr, "O gabinete não devolveu o status do comando.\n");
        return -1;
    }
    if (status_buf[0] != 0x03) {
        fprintf(stderr, "O gabinete devolveu uma resposta UAS inesperada (tipo %02x).\n", status_buf[0]);
        return -1;
    }
    if (status_buf[6] != 0) {
        if (status_p.actual > 16)
            print_sense(status_buf + 16, status_p.actual - 16);
        return 1;
    }
    if (data_in && data_len > 0) {
        if (data_p.status != LIBUSB_TRANSFER_COMPLETED)
            return -1;
        memcpy(data, data_buf, (uint32_t)data_p.actual < data_len ? (uint32_t)data_p.actual : data_len);
    }
    return 0;
}

static int check_identity(struct transport *t)
{
    uint8_t cdb[6] = {0x12, 0, 0, 0, 36, 0};
    uint8_t inquiry[36] = {0};
    if (scsi(t, cdb, sizeof(cdb), true, inquiry, sizeof(inquiry)) != 0) {
        fprintf(stderr, "O gabinete não respondeu à identificação (INQUIRY).\n");
        return -1;
    }
    if (verbose)
        fprintf(stderr, "  Identificação SCSI: \"%.8s\" \"%.16s\"\n", inquiry + 8, inquiry + 16);
    if (memcmp(inquiry + 8, "ROG", 3) != 0 || memcmp(inquiry + 16, "ESD-S1C", 7) != 0) {
        fprintf(stderr, "O dispositivo se identificou como \"%.8s\" \"%.16s\", e não como o ROG Strix Arion.\n",
                inquiry + 8, inquiry + 16);
        return -1;
    }
    return 0;
}

static int ene_write(struct transport *t, uint16_t reg, const uint8_t *data, uint8_t len)
{
    uint8_t cdb[16] = {0xEC, 0x41, 0x53, reg >> 8, reg & 0xff, 0, 0, 0, 0, 0, 0, 0, 0, len, 0, 0};
    uint8_t buf[32];
    memcpy(buf, data, len);

    if (scsi(t, cdb, sizeof(cdb), false, buf, len) != 0) {
        fprintf(stderr, "O gabinete não aceitou a escrita no registrador 0x%04X.\n", reg);
        return -1;
    }
    usleep(20000);
    return 0;
}

static int ene_write_byte(struct transport *t, uint16_t reg, uint8_t value)
{
    return ene_write(t, reg, &value, 1);
}

static int send_led_commands(struct transport *t, const struct request *req)
{
    if (req->has_colors) {
        /* O controlador guarda cada LED na ordem vermelho, azul, verde. */
        uint8_t buf[NUM_LEDS * 3];
        for (int i = 0; i < NUM_LEDS; i++) {
            buf[i * 3 + 0] = req->colors[i][0];
            buf[i * 3 + 1] = req->colors[i][2];
            buf[i * 3 + 2] = req->colors[i][1];
        }
        if (ene_write(t, ENE_REG_COLORS_EFFECT, buf, sizeof(buf)) != 0)
            return -1;
    }
    if (ene_write_byte(t, ENE_REG_MODE, req->mode) != 0 || ene_write_byte(t, ENE_REG_SPEED, req->speed) != 0 ||
        ene_write_byte(t, ENE_REG_DIRECTION, 0) != 0 || ene_write_byte(t, ENE_REG_APPLY, ENE_APPLY) != 0 ||
        ene_write_byte(t, ENE_REG_DIRECT, 0) != 0 || ene_write_byte(t, ENE_REG_APPLY, ENE_APPLY) != 0)
        return -1;
    if (req->save && ene_write_byte(t, ENE_REG_APPLY, ENE_SAVE) != 0)
        return -1;
    return 0;
}

static void find_endpoints(struct transport *t)
{
    struct libusb_config_descriptor *config;
    t->uas_alt = -1;
    if (libusb_get_config_descriptor(libusb_get_device(t->handle), 0, &config) != 0)
        return;

    const struct libusb_interface *iface = &config->interface[0];
    for (int a = 0; a < iface->num_altsetting; a++) {
        const struct libusb_interface_descriptor *alt = &iface->altsetting[a];
        /* 0x08/0x06/0x62 = armazenamento, SCSI transparente, UAS. */
        if (alt->bInterfaceClass != 0x08 || alt->bInterfaceSubClass != 0x06 || alt->bInterfaceProtocol != 0x62)
            continue;
        for (int e = 0; e < alt->bNumEndpoints; e++) {
            const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
            /* Cada endpoint traz um descritor 0x24 dizendo o papel dele: comando, status, entrada ou saída. */
            for (int i = 0; i + 3 < ep->extra_length && ep->extra[i] > 0; i += ep->extra[i]) {
                if (ep->extra[i + 1] != 0x24)
                    continue;
                switch (ep->extra[i + 2]) {
                case 1: t->uas_command = ep->bEndpointAddress; break;
                case 2: t->uas_status = ep->bEndpointAddress; break;
                case 3: t->uas_in = ep->bEndpointAddress; break;
                case 4: t->uas_out = ep->bEndpointAddress; break;
                }
                t->uas_alt = alt->bAlternateSetting;
            }
        }
    }
    libusb_free_config_descriptor(config);
}

static int claim_with_retry(libusb_device_handle *handle)
{
    int rc = LIBUSB_ERROR_OTHER;
    /* Logo depois da captura o macOS ainda está desmontando o driver de disco, e a abertura falha por instantes. */
    for (int attempt = 0; attempt < 20; attempt++) {
        rc = libusb_claim_interface(handle, 0);
        if (rc == 0)
            break;
        usleep(100000);
    }
    return rc;
}

static void stop_streams(struct transport *t)
{
    if (!t->streams)
        return;
    uint8_t eps[3] = {t->uas_status, t->uas_in, t->uas_out};
    libusb_free_streams(t->handle, eps, 3);
    t->streams = false;
}

static bool start_uas(struct transport *t)
{
    if (t->uas_alt < 0 || !t->uas_command || !t->uas_status || !t->uas_in || !t->uas_out) {
        fprintf(stderr, "O gabinete não oferece o modo UAS na USB.\n");
        return false;
    }
    int rc = libusb_set_interface_alt_setting(t->handle, 0, t->uas_alt);
    if (rc != 0) {
        fprintf(stderr, "Não foi possível selecionar o modo UAS: %s\n", libusb_error_name(rc));
        return false;
    }
    uint8_t eps[3] = {t->uas_status, t->uas_in, t->uas_out};
    rc = libusb_alloc_streams(t->handle, 2, eps, 3);
    if (rc < 1) {
        fprintf(stderr, "Não foi possível criar os streams do modo UAS: %s\n", libusb_error_name(rc));
        return false;
    }
    t->streams = true;
    return check_identity(t) == 0;
}

/* ---------- Fluxo completo ---------- */

static int talk_to_enclosure(const struct request *req)
{
    libusb_context *ctx = NULL;
    libusb_device_handle *handle = NULL;
    struct transport t = {0};
    bool captured = false;
    bool claimed = false;
    int result = 1;
    int rc;

    if (libusb_init(&ctx) != 0) {
        fprintf(stderr, "Não foi possível iniciar a libusb.\n");
        return 1;
    }
    if (verbose)
        libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_INFO);

    handle = libusb_open_device_with_vid_pid(ctx, ARION_VID, ARION_PID);
    if (!handle) {
        fprintf(stderr, "Não foi possível abrir o gabinete pela USB.\n");
        goto out;
    }
    t.ctx = ctx;
    t.handle = handle;
    find_endpoints(&t);

    rc = libusb_detach_kernel_driver(handle, 0);
    if (rc != 0) {
        fprintf(stderr, "O macOS não liberou o gabinete (%s). O programa precisa rodar com sudo.\n",
                libusb_error_name(rc));
        goto out;
    }
    captured = true;

    rc = claim_with_retry(handle);
    if (rc != 0) {
        fprintf(stderr,
                "O macOS não entregou a interface USB do gabinete (%s).\n"
                "O macOS só entrega a interface de um disco USB a programa iniciado pelo Terminal.\n"
                "Abra o aplicativo Terminal e rode o comando por lá, com sudo.\n",
                libusb_error_name(rc));
        goto out;
    }
    claimed = true;

    if (!start_uas(&t))
        goto out;
    if (send_led_commands(&t, req) != 0)
        goto out;
    result = 0;

out:
    if (claimed) {
        stop_streams(&t);
        libusb_release_interface(handle, 0);
    }
    if (captured) {
        rc = libusb_attach_kernel_driver(handle, 0);
        if (rc != 0 && verbose)
            fprintf(stderr, "  Devolução do gabinete ao macOS: %s\n", libusb_error_name(rc));
    }
    if (handle)
        libusb_close(handle);
    libusb_exit(ctx);
    return result;
}

static int apply(const struct request *req)
{
    struct scan before;
    scan_arion(&before);

    if (before.devices == 0) {
        fprintf(stderr, "Nenhum ROG Strix Arion conectado.\n");
        return 1;
    }
    if (before.devices > 1) {
        fprintf(stderr, "Há mais de um ROG Strix Arion conectado. Deixe só um e rode de novo.\n");
        return 1;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "Este comando precisa de sudo: o macOS só libera o gabinete para o root.\n");
        return 1;
    }

    if (before.ndisks > 0) {
        printf("Ejetando o disco do gabinete (%s)...\n", before.disks[0]);
        if (eject_disk(before.disks[0]) != 0) {
            fprintf(stderr, "Não foi possível ejetar o disco. Feche o que estiver usando o SSD e rode de novo.\n"
                            "Nada foi alterado no gabinete.\n");
            return 1;
        }
        struct scan check;
        scan_arion(&check);
        if (check.nmounts > 0) {
            fprintf(stderr, "O volume %s continua montado. Nada foi alterado no gabinete.\n", check.mounts[0]);
            return 1;
        }
    }

    /* Interromper no meio deixaria o gabinete fora do driver de disco até religar o cabo. */
    sigset_t block, previous;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGQUIT);
    sigprocmask(SIG_BLOCK, &block, &previous);

    printf("Enviando a configuração do LED...\n");
    int result = talk_to_enclosure(req);

    sigprocmask(SIG_SETMASK, &previous, NULL);

    if (result == 0)
        printf(req->save ? "LED configurado e gravado na memória do gabinete.\n"
                         : "LED configurado, sem gravar na memória do gabinete.\n");

    printf("Aguardando o SSD voltar...\n");
    for (int i = 0; i < 60; i++) {
        struct scan after;
        scan_arion(&after);
        if (after.nmounts > 0) {
            for (int m = 0; m < after.nmounts; m++)
                printf("Volume montado de novo em %s\n", after.mounts[m]);
            return result;
        }
        usleep(500000);
    }
    printf("O SSD não voltou sozinho em 30 segundos. Desconecte e conecte o cabo do gabinete.\n");
    return result;
}

static int show_info(void)
{
    struct scan s;
    scan_arion(&s);
    if (s.devices == 0) {
        printf("Nenhum ROG Strix Arion conectado.\n");
        return 1;
    }
    printf("ROG Strix Arion conectado (USB %04x:%04x).\n", ARION_VID, ARION_PID);
    if (s.ndisks == 0)
        printf("O disco do gabinete está ejetado.\n");
    for (int d = 0; d < s.ndisks; d++)
        printf("Disco: /dev/%s\n", s.disks[d]);
    for (int m = 0; m < s.nmounts; m++)
        printf("Volume montado: %s\n", s.mounts[m]);
    return 0;
}

/* ---------- Linha de comando ---------- */

static void usage(void)
{
    printf("Controla o LED do gabinete de SSD ASUS ROG Strix Arion.\n\n"
           "Uso:\n"
           "  arion-led info                         mostra o gabinete e os volumes (sem sudo, não altera nada)\n"
           "  sudo arion-led desligar                apaga o LED\n"
           "  sudo arion-led cor RRGGBB              cor fixa nos 4 LEDs\n"
           "  sudo arion-led cor RRGGBB RRGGBB RRGGBB RRGGBB\n"
           "                                         uma cor fixa para cada LED\n"
           "  sudo arion-led efeito NOME [RRGGBB]    liga um efeito\n\n"
           "RRGGBB é a cor em hexadecimal: FF0000 vermelho, 00FF00 verde, 0000FF azul, FFFFFF branco.\n"
           "Exemplo: sudo arion-led cor FF0000 00FF00 0000FF FFFFFF\n\n"
           "Opções:\n"
           "  --velocidade N    velocidade do efeito, de 1 (lenta) a 5 (rápida); padrão 3\n"
           "  --sem-gravar      não grava na memória do gabinete\n"
           "  -v                mostra a conversa com o gabinete\n\n"
           "Efeitos:\n");
    for (size_t i = 0; i < NUM_EFFECTS; i++)
        printf("  %-22s %s%s\n", effects[i].name, effects[i].label, effects[i].uses_color ? " (aceita cor)" : "");
    printf("\nOs comandos com sudo ejetam o SSD, configuram o LED e o SSD volta a montar sozinho.\n");
}

static bool parse_color(const char *text, uint8_t rgb[3])
{
    if (*text == '#')
        text++;
    if (strlen(text) != 6 || strspn(text, "0123456789abcdefABCDEF") != 6)
        return false;
    unsigned long value = strtoul(text, NULL, 16);
    rgb[0] = (value >> 16) & 0xff;
    rgb[1] = (value >> 8) & 0xff;
    rgb[2] = value & 0xff;
    return true;
}

static void fill_colors(struct request *req, const uint8_t rgb[3])
{
    for (int i = 0; i < NUM_LEDS; i++)
        memcpy(req->colors[i], rgb, 3);
    req->has_colors = true;
}

int main(int argc, char **argv)
{
    struct request req = {.mode = 0, .speed = 2, .save = true};
    const char *args[8];
    int nargs = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sem-gravar") == 0) {
            req.save = false;
        } else if (strcmp(argv[i], "-v") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--velocidade") == 0 && i + 1 < argc) {
            int speed = atoi(argv[++i]);
            if (speed < 1 || speed > 5) {
                fprintf(stderr, "A velocidade vai de 1 (lenta) a 5 (rápida).\n");
                return 2;
            }
            /* No controlador, 0 é a mais rápida e 4 a mais lenta. */
            req.speed = (uint8_t)(5 - speed);
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "--ajuda") == 0) {
            usage();
            return 0;
        } else if (nargs < 8) {
            args[nargs++] = argv[i];
        }
    }

    if (nargs == 0) {
        usage();
        return 2;
    }

    if (strcmp(args[0], "info") == 0 && nargs == 1)
        return show_info();

    if (strcmp(args[0], "desligar") == 0 && nargs == 1) {
        req.mode = 0;
        return apply(&req);
    }

    if (strcmp(args[0], "cor") == 0 && (nargs == 2 || nargs == 1 + NUM_LEDS)) {
        req.mode = 1;
        req.has_colors = true;
        for (int i = 0; i < NUM_LEDS; i++) {
            const char *text = nargs == 2 ? args[1] : args[1 + i];
            if (!parse_color(text, req.colors[i])) {
                fprintf(stderr, "Cor inválida: \"%s\". Use o formato RRGGBB, por exemplo FF0000.\n", text);
                return 2;
            }
        }
        return apply(&req);
    }

    if (strcmp(args[0], "efeito") == 0 && (nargs == 2 || nargs == 3)) {
        for (size_t i = 0; i < NUM_EFFECTS; i++) {
            if (strcmp(args[1], effects[i].name) != 0)
                continue;
            req.mode = effects[i].mode;
            if (nargs == 3) {
                uint8_t rgb[3];
                if (!effects[i].uses_color) {
                    fprintf(stderr, "O efeito \"%s\" não aceita cor.\n", effects[i].name);
                    return 2;
                }
                if (!parse_color(args[2], rgb)) {
                    fprintf(stderr, "Cor inválida: \"%s\". Use o formato RRGGBB, por exemplo FF0000.\n", args[2]);
                    return 2;
                }
                fill_colors(&req, rgb);
            }
            return apply(&req);
        }
        fprintf(stderr, "Efeito desconhecido: \"%s\". Rode \"arion-led --ajuda\" para ver a lista.\n", args[1]);
        return 2;
    }

    usage();
    return 2;
}
