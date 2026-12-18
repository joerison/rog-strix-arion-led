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

| Comando | O que faz |
|---|---|
| `./arion-led info` | Mostra o gabinete e os volumes dele. Não precisa de `sudo` e não altera nada. |
| `sudo ./arion-led desligar` | Apaga o LED. |
| `sudo ./arion-led cor RRGGBB` | Deixa os 4 LEDs acesos numa cor fixa. |
| `sudo ./arion-led cor RRGGBB RRGGBB RRGGBB RRGGBB` | Deixa cada um dos 4 LEDs numa cor fixa própria. |
| `sudo ./arion-led efeito NOME [RRGGBB]` | Liga um efeito animado. Alguns efeitos aceitam uma cor. |
| `./arion-led --ajuda` | Mostra os comandos, as opções e a lista de efeitos. |

O que acontece em cada comando com `sudo`:

1. O programa confere o que foi digitado. Se a cor ou o efeito estiver errado, ele avisa e para aqui, sem ejetar o
   disco e sem tocar no gabinete.
2. O programa ejeta o disco do gabinete. Se algum programa estiver com arquivo aberto no SSD, o macOS recusa, e o
   programa para sem alterar nada.
3. O programa envia a configuração do LED e grava na memória do gabinete.
4. O programa devolve o gabinete ao macOS e o volume volta a montar sozinho, em cerca de 5 segundos.

### Como escrever uma cor

A cor é escrita em hexadecimal, no formato `RRGGBB`: dois dígitos para o vermelho, dois para o verde e dois para o
azul, cada par indo de `00` (apagado) a `FF` (máximo). É o mesmo código de cor usado em HTML e em editores de
imagem, sem o `#` na frente (com o `#` o Terminal exige aspas: `'#FF0000'`). Maiúsculas e minúsculas valem igual.

| Cor | Código |
|---|---|
| Vermelho | `FF0000` |
| Verde | `00FF00` |
| Azul | `0000FF` |
| Branco | `FFFFFF` |
| Amarelo | `FFFF00` |
| Ciano | `00FFFF` |
| Magenta | `FF00FF` |
| Laranja | `FF6000` |
| Roxo | `8000FF` |

Exemplos:

```
sudo ./arion-led cor FF0000                          # vermelho nos 4 LEDs
sudo ./arion-led cor 0000FF                          # azul nos 4 LEDs
sudo ./arion-led cor FF0000 00FF00 0000FF FFFFFF     # vermelho, verde, azul e branco, um em cada LED
```

O comando `cor` aceita uma cor (vale para os 4 LEDs) ou exatamente quatro cores (uma para cada LED). Com duas ou
três cores o programa não envia nada e mostra a ajuda.

Não existe um comando de brilho, porque o controlador do gabinete não tem esse ajuste. Para uma luz mais fraca, a
saída é usar uma cor mais escura, com os mesmos valores divididos: `330000` no lugar de `FF0000` deve dar um
vermelho fraco.

### Efeitos

```
sudo ./arion-led efeito arco-iris
sudo ./arion-led efeito respirar 00AAFF
sudo ./arion-led efeito ciclo --velocidade 5
```

| Nome | O que o efeito faz | Aceita cor |
|---|---|---|
| `respirar` | A cor acende e apaga devagar. | Sim |
| `piscar` | A cor pisca. | Sim |
| `perseguir` | A cor corre pelos LEDs. | Sim |
| `perseguir-suave` | A cor corre pelos LEDs deixando rastro. | Sim |
| `ciclo` | Passa por todas as cores. | Não |
| `arco-iris` | Arco-íris correndo pelos LEDs. | Não |
| `ciclo-respirar` | Acende e apaga trocando de cor. | Não |
| `ciclo-perseguir` | Corre pelos LEDs trocando de cor. | Não |
| `ciclo-perseguir-suave` | Corre com rastro trocando de cor. | Não |
| `onda` | Onda de cores. | Não |
| `pulso` | Pulso de arco-íris. | Não |
| `cintilar` | Cintila em pontos aleatórios. | Não |

Nos efeitos que aceitam cor, a cor é opcional: sem ela, o efeito usa a última cor que foi enviada ao gabinete. Nos
efeitos que não aceitam cor, informar uma cor é erro, e o programa avisa sem enviar nada.

### Opções

| Opção | O que faz |
|---|---|
| `--velocidade N` | Velocidade do efeito, de 1 (lenta) a 5 (rápida). O padrão é 3. Não muda nada no `cor` nem no `desligar`. |
| `--sem-gravar` | Aplica a configuração sem gravar na memória do gabinete. Sem essa opção, o programa sempre grava. |
| `-v` | Mostra a conversa com o gabinete, comando por comando. Serve para investigar quando algo não funciona. |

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
