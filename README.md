# Gerenciador de Usuário

Substituto simples do Mugshot para o ambiente **XFCE**, escrito em C com **GTK+ 3** e **GIO** (`GDBus`). Permite alterar a foto de perfil, o nome de exibição e o e-mail do usuário atual.

## Funcionalidades

- Recorte circular com zoom e arraste para a foto de perfil.
- Salva a imagem em `~/.face` e envia ao `AccountsService` (`org.freedesktop.Accounts`) para integração com o LightDM e menus do XFCE.
- Fallback para `~/.face` com permissão de travessia (`setfacl`) para o usuário `lightdm` quando o `AccountsService` não estiver disponível.
- Atualização de nome de exibição e e-mail via `AccountsService`.

## Dependências

- Compilação: `gcc`, `make`, `pkg-config`, `libgtk-3-dev`
- Execução (opcionais/recomendados): `accountsservice`, `acl`

## Compilar e instalar

```
make
sudo make install
```
Para remover:

```
sudo make uninstall
```
## Licença

Este projeto está licenciado sob a licença **GPL-3.0** — veja o arquivo [LICENSE]([https://github.com/ogoncas/gerenciador-usuario/LICENSE](https://github.com/ogoncas/gerenciador-usuario/blob/main/LICENSE)) para mais detalhes.
