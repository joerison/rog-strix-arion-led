# arion-led

Ferramenta de linha de comando que desliga e controla, no macOS, o LED do gabinete de SSD ASUS ROG Strix Arion
(USB `0B05:1932`). A ASUS só oferece esse controle pelo Armoury Crate, que é para Windows.

## Como compilar

Precisa das ferramentas de linha de comando do Xcode e da libusb do Homebrew:

```
brew install libusb
make
```

O binário `arion-led` fica na própria pasta. Para usar de qualquer lugar: `sudo make install` (copia para
`/usr/local/bin`).

## Como usar

Os comandos que mexem no LED precisam de `sudo` e precisam ser rodados **pelo aplicativo Terminal** do macOS.

```
./arion-led info                          # mostra o gabinete e os volumes; não precisa de sudo e não altera nada
sudo ./arion-led desligar                 # apaga o LED
sudo ./arion-led cor FF0000               # cor fixa nos 4 LEDs
sudo ./arion-led cor FF0000 00FF00 0000FF FFFFFF    # uma cor para cada LED
sudo ./arion-led efeito respirar 00AAFF   # efeito com cor
sudo ./arion-led efeito arco-iris --velocidade 4
```

`./arion-led --ajuda` lista todos os efeitos. Opções: `--velocidade N` (1 lenta a 5 rápida), `--sem-gravar` (não
grava na memória do gabinete) e `-v` (mostra a conversa com o gabinete).

O que acontece em cada comando com `sudo`:

1. O programa ejeta o disco do gabinete. Se algum programa estiver com arquivo aberto no SSD, o macOS recusa, e o
   programa para sem alterar nada.
2. O programa envia a configuração do LED e grava na memória do gabinete.
3. O programa devolve o gabinete ao macOS e o volume volta a montar sozinho, em cerca de 5 segundos.

## Por que o programa precisa de sudo, do Terminal e de ejetar o disco

- O LED é de um controlador ENE dentro do gabinete, comandado por um comando SCSI de fabricante. O macOS não
  permite mandar comando SCSI para um disco USB em uso.
- Por isso o programa tira o gabinete do driver de disco do macOS (captura pela libusb, que só o root pode fazer) e
  conversa direto pela USB, no protocolo UAS. Com o disco montado isso equivaleria a arrancar o cabo, daí a ejeção
  antes.
- O macOS só entrega a interface USB de um disco a programa iniciado pelo Terminal. Iniciado por outro aplicativo
  (script com janela de senha, por exemplo), o programa recebe "not permitted", mesmo como root, e avisa isso na
  mensagem de erro.

## Protocolo do LED

Comando SCSI de 16 bytes `EC 41 53 <registrador alto> <registrador baixo> 00 ... <tamanho no byte 13>`, com os dados
na etapa de saída. Registradores usados:

| Registrador | Função |
|---|---|
| `0x8160` | Cores dos 4 LEDs, 3 bytes por LED, na ordem vermelho, azul, verde |
| `0x8021` | Modo: 0 desligado, 1 cor fixa, 2 a 13 efeitos |
| `0x8022` | Velocidade: 0 mais rápida, 4 mais lenta |
| `0x8023` | Direção do efeito |
| `0x8020` | Modo direto (0 = usa o modo do registrador `0x8021`) |
| `0x80A0` | `0x01` aplica, `0xAA` grava na memória do gabinete |

O gabinete não aceita leitura desses registradores, então não há como consultar a configuração atual.

Fonte do protocolo: OpenRGB, `Controllers/ENESMBusController` (interface `ROGArion`), que controla este gabinete no
Windows e no Linux. A camada SCSI do OpenRGB para macOS não funciona, e foi por isso que esta ferramenta nasceu.

## Detalhes técnicos que só o teste no gabinete mostrou

- **Programa iniciado fora do Terminal:** a captura do gabinete acontece, mas `IOServiceOpen` na
  `IOUSBHostInterface` devolve `0xe00002e2` (not permitted). A libusb mostra isso como
  `IOCreatePlugInInterfaceForService: out of resources` em `libusb_claim_interface`. Esperar e tentar de novo não
  resolve, e a API IOUSBHost da Apple falha do mesmo jeito.
- **Bulk-Only depois da captura:** selecionar a interface alternativa 0 funciona e o envio do comando é aceito, mas o
  gabinete não devolve a resposta (tempo esgotado). A causa provável é que ele continua internamente em UAS, o modo
  que o macOS usava antes da captura.
- **UAS:** interface alternativa 1, com streams. Os endpoints são `0x04` (comando), `0x83` (status), `0x81` (dados de
  entrada) e `0x02` (dados de saída). A etiqueta do comando tem que ser igual ao número do stream, e as leituras de
  status e de dados ficam à espera antes de o comando ser enviado.

## O que já foi testado

Testes de 18/12/2026, MacBook Pro com Apple Silicon, macOS 26.6.2, libusb 1.0.30:

- `desligar`: o gabinete respondeu à identificação, aceitou todos os comandos, inclusive o de gravar, e o LED
  apagou (confirmado olhando o gabinete).
- Ejetar e devolver o gabinete: o volume voltou a montar sozinho em todas as execuções.
- O modo Bulk-Only da USB não respondeu neste gabinete depois da captura; por isso a ferramenta usa só o UAS.

Ainda não testado: `cor`, `efeito`, e se a configuração gravada continua valendo depois de desconectar o cabo.
