# Online Play with Steam or Epic

You can play online with up to three friends using **Steam Networking** or **Epic Online Services**. Both services route all traffic through relay servers so other players do not see your IP address (Valve or Epic sees it as the relay provider). The game never connects to Nintendo's servers.

**Important:** Valve's and Epic's library files are **not** included in this project. SPR Recomp only has its own small helper programs. You add Valve's or Epic's library yourself under their terms.

**Use Steam first if you can.** Epic Online Services takes more setup because your group must register its own free Epic product.

### Is the helper program there?

Steam and Epic each need a small helper program from this project:

- `net/steam/spr-steam-bridge.exe` (Windows) or `net/steam/spr-steam-bridge` (Linux)
- `net/eos/spr-eos-bridge.exe` (Windows) or `net/eos/spr-eos-bridge` (Linux)

Not every package or build of the game has them, because they are built apart from the game with Valve's or Epic's own SDK. If yours are missing, use a package that includes them or build them yourself: [Steam helper](../tools/steam_bridge/README.md), [Epic helper](../tools/eos_bridge/README.md). [LAN](multiplayer-lan.md) and [Direct connection](multiplayer-direct.md) need neither.

Neither service has been tested on macOS.

For shared radio controls, starting a raid, and leaving a room, see the [Multiplayer Guide](multiplayer.md). For home-network play, see [LAN Play](multiplayer-lan.md). For playing online without Steam or Epic, see [Direct Connection](multiplayer-direct.md).

---

## Option 1: Steam Networking

### What you need

- A Steam account and the Steam client running and signed in.
- Everyone in the group must be a direct Steam friend of the host.
- The same version of SPR Recomp and the same version of the game on every PC.
- Each player adds their own copy of Valve's Steamworks library file.

### 1. Add Valve's library file

Valve's library is not shipped with SPR Recomp. You get it directly from Valve's Steamworks SDK:

1. Open `https://partner.steamgames.com/downloads/list`, sign in with your Steam account, accept Valve's agreement, and download the Steamworks SDK ZIP file.
2. Open `net/steam/` next to the game executable. You can also open it from the game by pressing **F1**, opening **Network**, and choosing **Open the Steam folder**.
3. Leave the existing files in `net/steam/` as they are (`spr-steam-bridge.exe` on Windows or `spr-steam-bridge` on Linux, plus `steam_appid.txt`).
4. Copy Valve's library from the Steamworks SDK ZIP into `net/steam/`:
   - **Windows:** open `sdk/redistributable_bin/win64/` in the ZIP and copy `steam_api64.dll` into `net/steam/`. Take `steam_api64.dll` from `win64`, not `steam_api.dll`.
   - **Linux / SteamOS:** open `sdk/redistributable_bin/linux64/` in the ZIP and copy `libsteam_api.so` into `net/steam/`. Make sure `spr-steam-bridge` is marked executable (`chmod +x`).
5. Start Steam and sign in, then start the game.
6. Press **F1** and open **Network**. The row **Steam SDK file** should now say **Installed**.
7. Leave **Online Play uses** on **Automatic** (which prefers Steam when installed) or select **Steam Networking**.

### 2. Host, join, and invite

1. Agree on one player to be the host. Everyone else must be a direct Steam friend of that host.
2. In camp, the host walks to the radio, chooses **Online Play**, and selects **Host for friends**. Wait until you see "You opened a room."
3. Friends walk to the radio, choose **Online Play**, and select **Join a friend**. The game finds the room of a Steam friend by itself, so nobody has to send an invitation. It searches for 45 seconds and also takes an invitation accepted in Steam.
4. The host waits for "A friend is in your room (2 of 4)." and presses **Y** to create a room inside the game. The others pick it from the list (press **X** to refresh).
5. To end the connection and choose **Online Play** or **Local Play** again, hold **ZR** in the room list. If the host does that, everyone is out. A communication error right after it means nothing.

![The question at the radio: Host for friends, Join a friend or Cancel](images/multiplayer/steam-question.png)

The host can remove a player in **F1 > Network**: see [Remove a player](multiplayer.md#5-remove-a-player-host-only).

While you play over Steam, Steam shows the game as **Spacewar** (Valve's test AppID `480`).

### Steam room settings in F1 > Network

In **F1 > Network** under **Steam Networking**, **Steam room** controls what happens at the radio:

- **Ask each time** (default): Asks at the radio whether to **Host for friends** or **Join a friend**.
- **Automatic**: Searches for a friend's room for 12 seconds and opens a room for friends if none is found.
- **Host for friends**: Always opens a room for direct Steam friends.
- **Host, invitation only**: Opens a room for invited Steam friends only. You can send or accept invitations from the Steam Friends list while the game is connected.
- **Join a friend**: Searches for a friend's room and accepts invitations for 45 seconds.

### Steam troubleshooting

- **Two players both see "You opened a room.":** You opened two separate rooms and cannot meet (this often happens if two people use **Automatic** at the same time). Hold **ZR** in the room list, let the host choose **Host for friends** first, and have everyone else choose **Join a friend**.
- **Steam SDK file says "Missing files" or "Not installed":** Check that `net/steam/` contains all three files: the helper (`spr-steam-bridge.exe` or `spr-steam-bridge`), `steam_appid.txt`, and Valve's library (`steam_api64.dll` on Windows, not `steam_api.dll`; `libsteam_api.so` on Linux).
- **Friends cannot find your room:** Make sure Steam is running and signed in for everyone, every guest is a direct Steam friend of the host, and everyone has the same game version.

---

## Option 2: Epic Online Services (optional)

Use Epic Online Services only if your group does not want to use Steam. Each group must register its own free Epic product. This project does not provide an Epic product or credentials, and does not include Epic's library file.

### Before you start

- This is an unofficial project and is not affiliated with, endorsed by, or supported by Nintendo, Epic Games, or Valve.
- One person in the group creates the Epic product (the owner) and accepts Epic's developer agreement (`https://dev.epicgames.com/services/terms/agreements`). Read that agreement yourself before proceeding, especially the terms on credentials, intellectual property, indemnity, and termination.
- Consider using a separate Epic account for this, not the account that holds your games and purchases.
- Epic may limit, suspend, or close a product or account. This project cannot prevent or undo that.
- Other players in the group do **not** need an Epic account. Each PC signs in with an anonymous Device ID tied to that computer.
- Everyone in a session must use the same five values from the same Epic product.

### 1. Create the Epic product (owner only, once)

Epic's portal layout can change slightly over time.

1. Sign in at `https://dev.epicgames.com/portal`, accept Epic's agreement, create an organization if asked, and select **Create Product**. Pick a neutral name that does not identify you and does not use game or company trademarks.
2. Open **Product Settings > Clients** and add a new client policy of type **Peer2Peer**. Do not use a trusted server policy.
3. Add a new client that uses this **Peer2Peer** policy. Note the **Client ID** and **Client Secret**.
4. Note the **Product ID**, **Sandbox ID**, and **Deployment ID** (usually under **SDK Download & Credentials**). The default sandbox and deployment work fine.

### 2. Create `eos_config.ini` (every player)

1. Open `net/eos/` next to the game executable (or choose **Open the Epic folder** in **F1 > Network**).
2. Copy `eos_config.example.ini` to `eos_config.ini`. On Windows, make sure the file is not accidentally saved as `eos_config.ini.txt`.
3. Fill in the five values from the owner's Epic product, without quotes:

```ini
product_id =
sandbox_id =
deployment_id =
client_id =
client_secret =
product_name = SPR EOS Bridge
product_version = 1.0
```

**Treat these five values like a password.** Never post them publicly, commit them to a repository, or include them in a shared game folder. Share them only privately with people you trust, as far as Epic's agreement allows. If they leak, delete the client in the Epic portal and create a new one.

### 3. Add Epic's library file

Epic's library is not included in SPR Recomp.

- **On Windows (in-game download):**
  1. Start the game, press **F1**, and open **Network**.
  2. Choose **Epic SDK**.
  3. Read the question (you can select **Read the licence**) and choose **Accept and install**.
  4. The game downloads `EOSSDK-Win64-Shipping.dll` (19 MB, SDK 1.20.1.3) from the public GitHub repository of the EOS plugin for Unity (`https://github.com/EOS-Contrib/eos_plugin_for_unity`) and verifies its SHA-256 hash before using it. No restart is needed.
  5. If you prefer, you can copy `EOSSDK-Win64-Shipping.dll` (version 1.20.1.3) directly from the EOS C SDK you downloaded from Epic into `net/eos/` instead.
- **On Linux:**
  - The in-game download is only available on Windows. Download the EOS C SDK from the Epic Developer Portal yourself and copy `libEOSSDK-Linux-Shipping.so` into `net/eos/` next to `spr-eos-bridge` and `eos_config.ini`.

### 4. Select Epic Online Services in F1 > Network

In **F1 > Network**, set **Online Play uses** to **Epic Online Services**. If you leave it on **Automatic** and Steam is also installed, the game picks Steam instead.

### 5. Play with room codes

1. In camp, walk to the radio and choose **Online Play**. By default (**Epic room** set to **Ask each time**), the game asks whether to **Host a room** or **Join with a code**.
2. **Host:** Choose **Host a room**. The game shows a 12-character code (`XXXX-XXXX-XXXX`) and copies it to your clipboard. Send it privately to up to three friends. You can copy it again anytime in **F1 > Network > Copy room code**.
3. **Friends:** Copy the full 12-character code including both dashes before choosing **Join with a code** at the radio. Check the code and select **Join**. You can also paste it with **Paste room code**, type it, or enter it with a controller.
4. The host waits for "A friend is in your room (2 of 4)." and creates a room with **Y**. The others pick it in the list (**X** refreshes it).
5. Hold **ZR** in the room list to end the connection and choose again. If the host does that, everyone is out and the next room has a new code. A communication error right after it means nothing.

![The question at the radio: Host a room, Join with a code or Cancel](images/multiplayer/epic-question.png)

![Entering a friend's room code, with a button to paste it](images/multiplayer/epic-code.png)

The host can remove a player in **F1 > Network**: see [Remove a player](multiplayer.md#5-remove-a-player-host-only).

If you change **Epic room** in **F1 > Network** to **Host a room** or **Join with a code**, the radio skips the question. With **Join with a code**, paste your friend's code in **F1 > Network > Paste room code** before using the radio.

Room codes stay in memory only. They are never saved to `spr.ini` or written to log files.

### Epic troubleshooting

- **Epic SDK says "Missing files":** Check that `net/eos/` contains the helper (`spr-eos-bridge.exe` on Windows or `spr-eos-bridge` on Linux), Epic's library (`EOSSDK-Win64-Shipping.dll` on Windows or `libEOSSDK-Linux-Shipping.so` on Linux), and `eos_config.ini` (not `eos_config.ini.txt`).
- **Cannot connect:** Check that all five values in `eos_config.ini` are filled in with no quotes and that the client policy type in the Epic portal is **Peer2Peer**.
- **Friends cannot find your room:** Check that everyone has the same five values and the same game version. Make sure friends copy the code with both dashes, or host a new room and send the new code.
- **Online Play uses Steam instead of Epic:** Open **F1 > Network** and set **Online Play uses** to **Epic Online Services**.

---

## Safety

Only play with people you trust.

Both Steam and Epic hide your IP address from other players and keep strangers out of the game session. However, the game itself reads whatever packets admitted players send, and it was made for a console rather than a PC.

- On Steam, another friend in the lobby could invite someone outside the host's friends list to take a lobby seat, even though the host refuses them a game slot and network session.
- On Epic, anyone who gets a room code may be able to join that room. Send room codes only in private messages to people you trust.
