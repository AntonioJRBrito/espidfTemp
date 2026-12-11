# DispTemp

Sensor de temperatura e umidade (AHT10) para a CentralHome, baseado em ESP32-C3 com ESP-IDF 5.5.1.

## O que faz

- Lê o AHT10 a cada 10 s e calcula o alarme ("acima de" ou "abaixo de" um setpoint, com histerese de 1 °C).
- Publica as leituras no broker MQTT da CentralHome (`CTR/<id>`) e atende pedidos em `DSP/<id>`.
- Emula uma lâmpada Hue para a Alexa: "ligada" significa alarme ativo.
- Tem uma página de configuração (Wi-Fi, nome, alarme, senha e firmware) no AP do próprio sensor e na rede local.

## LED de status

| Estado | LED |
|---|---|
| Conectado, sem alarme | verde fixo |
| Conectado, com alarme | vermelho fixo |
| Sem rede | pisca na cor do alarme |
| Falha no sensor AHT | vermelho e verde alternados |

## Acesso e segurança

- O AP do sensor (nome = nome do sensor) fica sempre ligado e aberto.
- A página nunca recebe senhas. O login é conferido pelo firmware: a senha é a exclusiva, se ativada, ou a do Wi-Fi.
- Após 5 erros de senha, o login fica bloqueado por 60 s.
- Sem login, só é possível configurar o Wi-Fi, e apenas pelo AP enquanto o sensor está fora da rede.
- O WebSocket recusa conexões cuja `Origin` não seja a própria página do sensor.

## CentralHome

O sensor descobre a central pelos anúncios SSDP `TRUEIACTR`:

- Pareia com a primeira central que anunciar e grava o ID dela.
- Depois disso, só aceita anúncios com esse ID cujo MAC, conferido na tabela ARP, seja o mesmo do ID.
- Se a central mudar de IP, o cliente MQTT é recriado.
- O botão "Esquecer central" na página desfaz o pareamento.

## Firmware (OTA)

- Lista e baixa de `https://ia.srv.br/firmware/tmp/` (`version.vrs` + `*.bin`).
- Só instala imagens do mesmo projeto (`DispTemp`) e do mesmo chip.
- O rollback está ativo: um firmware novo que não obtenha IP em 5 minutos volta à versão anterior.
- A versão exibida vem de `PROJECT_VER` no `CMakeLists.txt`. Atualize a cada release.

## Build e gravação

```
idf.py set-target esp32c3   # somente na primeira vez, sem sdkconfig
idf.py build
idf.py -p COM3 flash         # bootloader + partições + app
python flash_app0.py COM3    # só o app na partição app0
python flash_factory.py COM3 # build/DispTemp_factory.bin na partição factory
```

O `sdkconfig` não é versionado. As opções essenciais (rollback, WebSocket, otimização para tamanho etc.) ficam em `sdkconfig.defaults`.

## Hardware

- AHT10: SDA no GPIO1, SCL no GPIO3.
- LEDs: vermelho no GPIO18 e verde no GPIO19 (ativos em nível baixo).
- No ESP32-C3, os GPIO18/19 são o USB D-/D+. Depois do boot, o USB-Serial-JTAG deixa de funcionar, então grave pela UART ou com a placa em modo download.
- Projeto da placa em `Esquematico/` (não versionado) e invólucro em `Involucro/`.
