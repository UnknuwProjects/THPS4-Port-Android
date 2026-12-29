# Changelog

[English](CHANGELOG.md) · [Bahasa Indonesia](CHANGELOG.id.md) · [Español](CHANGELOG.es.md) · [Português](CHANGELOG.pt.md)

O que mudou em cada lançamento público do THPS4 Android, o mais recente primeiro.

## 1.2.1 - 29 de dezembro de 2026

- **Proporção de tela 4:3 corrigida.** Escolher 4:3 agora dá uma imagem 4:3 de verdade em vez de uma imagem widescreen espremida. Reinicie o jogo uma vez depois de mudar a proporção de tela.

## 1.2.0 - 7 de dezembro de 2026

- **Modelos 3D personalizados para packs de personagens.** Um pack pode trazer seu próprio modelo para cada parte do skater: cabeça, torso, pernas, corpo, tênis e o formato do shape. O skater original nunca é tocado.
- **Texturas que ficam.** Os packs podem apontar a textura de repintura de um skater original para a sua própria arte com head_texture, shirt_texture, pants_texture e shoes_texture.
- **Conversor de modelos OBJ.** tools/model_converter.py transforma um OBJ Wavefront em modelo do jogo, com grupos de ossos para animação e bake de textura PNG. Veja docs/MODS.md.
- **Mods de exemplo incluídos.** ModPohonSawit.zip é um coqueiro skater sobre uma jangada de troncos; ModContohLengkap.zip mostra texturas arco-íris numeradas, um corpo remodelado e uma voz de skater personalizada. Os dois trazem seu próprio guia dentro.

## 1.1.0 - 30 de novembro de 2026

- **Espanhol e português do Brasil.** O jogo inteiro, todos os 2.632 textos, mais o painel e o launcher, agora falam espanhol e português do Brasil junto com inglês e indonésio.
- **Textos de fase traduzidos.** Diálogos, nomes e descrições de objetivos de cada fase, 610 textos, também traduzidos.
- **Todas as configurações moram dentro do jogo.** Configurações do Port no menu de opções guarda gráficos, controles, mapeamento de botões, layout touch, música, cheats e sobre, em seus próprios submenus.
- **Jogar Online pelo menu do próprio jogo.** Crie ou entre em uma sala com nome antes de escolher seu skater, com opção Servidor ou LAN. Sem digitar endereços.
- **System Link, até 8 jogadores** por LAN e Wi-Fi. O convidado aperta Start uma vez e cai direto na fase do anfitrião.
- **Feito para celulares fracos.** Preset leve, resolução dinâmica e limite de 90 FPS.
- **Registro de fechamento.** Se o jogo fechar sozinho, ele escreve um registro no thps4.log antes.
- **Cópias reempacotadas não abrem mais.** O jogo confere a própria assinatura ao iniciar e para se não for a oficial.

## 1.0.3 - 19 de novembro de 2026

- **Desbloquear todas as fases funciona.** Agora ele liga o mesmo interruptor que o código de cheat do próprio jogo liga.
- **Cheats novos: dinheiro infinito e Pro Points completos.** O dinheiro fica em 999.999 e os Pro Points nos 190 completos. As escolhas ficam salvas.
- **Controles touch se comportam em jogos de 2 jogadores.** Os botões na tela ficam para o jogador que precisa deles, cada um com sua própria transparência.
- **O mouse é um analógico direito de verdade**, com movimento capturado e slider de sensibilidade.
- **O painel rola e navega** como deveria, também com controle.
- **Atualizações baixam dentro do launcher**, com barra de progresso e velocidade ao vivo, depois passam para o instalador do celular.

## 1.0.2 - 19 de novembro de 2026

- **O 2P Online não divide mais no meio da sessão.** O jogo espera o outro celular em vez de adivinhar os comandos dele. Uma sessão só termina depois de 20 segundos de silêncio, e o painel diz o motivo.
- **Chamar para jogar é um toque.** Botões de copiar para seu código de anfitrião e seu IP, e um botão de colar onde você digita um código.
- **O modo 30 FPS mantém a velocidade do jogo.** O limite segura o que chega à tela, não o jogo. O medidor de FPS conta os frames que chegam à tela.
- **Configurações de cheat ficam salvas** entre sessões.

## 1.0.1 - 19 de novembro de 2026

- **Tela preta em celulares com Vulkan 1.1 corrigida**, por exemplo o Galaxy S9. O renderizador exigia uma função do Vulkan 1.2 que nunca usava; agora fica na base Vulkan 1.1.

## 1.0.0 - 19 de novembro de 2026

Primeiro lançamento público.

- O jogo completo: career, free skate, create-a-skater, 2P em tela dividida. Os dados do jogo não estão incluídos; o port lê seus próprios dados ou ISO da pasta THPS4.
- **Launcher: importar ISO** encontra um ISO no seu armazenamento e move para a pasta THPS4.
- **Configurações do Port dentro do jogo**, no menu de opções próprio: gráficos, idioma, créditos.
- **Tradução completa para indonésio**, 2.632 textos, mais inglês.
- Painel de configurações e overlay de desempenho (L3+R3): FPS, GPU, CPU, RAM, bateria.
- Suporte a mods: packs de personagens, packs de texturas, música personalizada.
- Painel de cheats com os 19 cheats do próprio jogo mais desbloqueios extras.
- Proteção de save: saves feitos com skater de mod continuam carregando depois que o mod é removido.
- Multiplayer System Link mais 2P Online experimental.
