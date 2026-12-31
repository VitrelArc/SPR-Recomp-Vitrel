# Online Play over Direct Connection

Direct connection lets up to three friends connect straight to the host's PC with no server in between. The game never connects to Nintendo's servers.

**Use Steam first if you can.** See [Steam and Epic](multiplayer-steam-epic.md). Steam hides your IP address and needs no router setup.

**Privacy and safety notice:** Because there is no server in between, your friends can see the host's IP address, and the host can see every friend's IP address. Someone who knows your IP address can disturb your internet connection, even after you stop playing. Only play with people you trust. The connection keeps strangers out, but the game itself reads whatever admitted players send, and it was made for a console rather than a PC.

Everything you need is already in `net/direct/` next to the game (`spr-direct-bridge.exe` on Windows, `spr-direct-bridge` on Linux; macOS has no direct connection). No extra download is needed.

For shared radio controls, starting a raid, and leaving a room, see the [Multiplayer Guide](multiplayer.md). For home-network play, see [LAN Play](multiplayer-lan.md).

---

## For the host

### 1. Check your public IPv4 address (CGNAT check)

Before changing router settings, make sure your internet connection has its own public IPv4 address:

1. Turn off any VPN on the hosting PC before checking, and keep it off while hosting over the internet.
2. Open your router's admin page and find its **WAN** (or **Internet**) IPv4 address (for example, `203.0.113.10`).
3. Open a "what is my IP" page in your browser and compare the two addresses.
4. Check for a mismatch or private/shared address:
   - If the two addresses do **not** match, or your router's WAN address starts with `100.64.` to `100.127.`, `10.`, `192.168.`, or `172.16.` to `172.31.`, then either your internet provider shares one IPv4 address between customers (**CGNAT**), or there is a second router in your house (for example, an ISP modem/router in front of your own router).
   - **With CGNAT:** You cannot host over direct IPv4 on that line. Use [Steam or Epic](multiplayer-steam-epic.md) instead, or let another friend host.
   - **With a second router at home:** Forward the UDP port on the outer router to the inner router as well (or set the outer box to bridge mode).

### 2. Give this PC a fixed local address

1. Open your router's DHCP or LAN settings.
2. Reserve a fixed local IPv4 address (for example, `192.168.1.50`) for the hosting PC.

Without a fixed local address, your PC may receive a different address after a restart and your port-forwarding rule will stop working.

### 3. Forward one UDP port in your router

1. In your router's port-forwarding settings, add a rule for **UDP port 28472** (UDP only, not TCP).
2. Point it to this PC's fixed local address (for example, `192.168.1.50`) and port `28472`.

If you change **Port** in **F1 > Network** (allowed values: `1024` to `65535`, except `35000` and `49152`), forward that UDP port instead. Port changes apply to the next room you open.

### 4. Allow the connection in Windows Firewall (Windows)

**Never turn Windows Firewall off.**

The first time you host, Windows Firewall may ask whether `spr-direct-bridge` may communicate on your network. Tick the network type in use (**Private** or **Public**) and choose **Allow** (this needs administrator rights).

On a network marked as **Public**, Windows may block the program silently without asking. Also note that clicking **Allow** on the prompt allows `spr-direct-bridge` on all ports for that network type, which is wider than a manual rule for just this one UDP port.

If you clicked Cancel, closed the prompt, Windows blocked it without asking, or you want to allow only this one UDP port:

1. Open **Windows Defender Firewall with Advanced Security** from the Start menu (needs administrator rights).
2. Click **Inbound Rules**, find every entry for `spr-direct-bridge`, and delete any red block rules.
3. Click **New Rule...** and create a new Inbound Rule:
   - **Rule Type:** **Program**
   - **Program path:** browse to `net\direct\spr-direct-bridge.exe` in your game folder
   - **Action:** **Allow the connection**
   - **Profile:** tick the network type in use
4. Open the new rule's **Properties**, go to the **Protocols and Ports** tab, set **Protocol type** to **UDP**, and set **Local port** to **Specific Ports**: `28472` (or your chosen port).

This allows traffic only for `spr-direct-bridge.exe` on that single UDP port.

### 5. Set your internet address and open a room

1. In the game, press **F1** and open **Network**.
2. Set **Online Play uses** to **Direct connection**.
3. Open **Internet address** and enter or **Paste** your public IPv4 address (for example, `203.0.113.10`, the WAN/Internet address shown by your router), then choose **Save**.
   - The game does not look up your address for you.
   - Your address is stored locally in `net/direct/` (never in `spr.ini`) and is only written into invitations you copy.
   - After saving, the row displays **Set (hidden)**. Use **Show internet address** to display it for 10 seconds, or open **Internet address** and choose **Forget it** to clear it.
4. Walk to the radio in camp and choose **Online Play**.
5. Read the privacy warning and choose **Continue**.
6. If **Room** in **F1 > Network** is set to **Ask each time** (the default), choose **Host a room**.

![The question at the radio: Host a room, Join with an invitation or Cancel](images/multiplayer/direct-question.png)

### 6. Send invitations (`Internet` or `My home`)

When you open a room with a public internet address set, the first Internet invitation is copied to your clipboard automatically. Send it to your friend in a private chat.

By default, an invitation lets **one friend** in and **expires after 10 minutes**.

While your room is open, you can copy additional invitations in **F1 > Network**:

- **Copy invitation for: Internet**: For friends outside your home, using the **Internet address** you entered.
- **Copy invitation for: My home**: For a friend on your own home network or in the same VPN. It does not work over the internet and needs no router port forward.

### 7. The six-digit code and the question over the game

By default, **Ask before letting somebody in** is turned on in **F1 > Network**.

When a friend uses your invitation to knock:

1. A six-digit code appears on both your screen and your friend's screen.
   - While you are in camp (and **Show join requests over the game** is on), the request pops up as a question over the game.
   - During a raid, you get a message ("A player wants to join, code ... Open the menu to answer.") and answer in **F1 > Network**.
   - Join requests always appear in **F1 > Network** as well.
2. Compare the six digits with your friend (for example over voice or private chat).
3. If the six digits match, choose **Let in**. Otherwise choose **Refuse**.

![A player wants to join, with a six-digit code and the buttons Let in, Decide later and Refuse](images/multiplayer/direct-request.png)

You have **one minute** to answer each request. Pressing **B**, pressing **F1**, or choosing **Decide later** leaves the request waiting in **F1 > Network**.

If you prefer not to see popups in camp, turn off **Show join requests over the game** in **F1 > Network** to get only the message.

While hosting, **F1 > Network** also shows **Players in your room** (**Player 2**, **Player 3**, **Player 4**) with a **Remove** button next to each player. A removed player needs a new invitation to join again.

### 8. One invitation for the squad

If you do not want to copy a separate invitation for each friend, turn on **One invitation for the squad** in **F1 > Network** (off by default).

- New invitations created with this option on allow up to **three requests** and end when the room fills up or after **10 minutes**.
- Every request uses one of the three places, even if you choose **Refuse**.
- Squad invitations **always** ask you to confirm each player's six-digit code, even if **Ask before letting somebody in** is turned off.
- Anyone who has the invitation can use up all three requests, so share it only with your squad and copy a new invitation if needed.

### 9. Clean up afterwards

When you finish hosting:

1. Hold **ZR** in the room list to close the room and network session.
2. Remove or disable the UDP `28472` port-forwarding rule in your router.

---

## For friends joining

You do **not** need to change your router, forward any port, or enter your own IP address.

1. In **F1 > Network**, set **Online Play uses** to **Direct connection**.
2. Copy the invitation your host sent you. (You can also paste it ahead of time with **Paste invitation** in **F1 > Network**, which then shows **Ready**. Invitations are never saved to disk.)
3. Walk to the radio in camp, choose **Online Play**, choose **Continue** on the warning, and choose **Join with an invitation**.
4. The game picks up your copied invitation automatically. Choose **Join**.

   ![The invitation you copied is ready, with the button Join](images/multiplayer/direct-join.png)

5. Read out or send your six-digit code to the host and wait to be let in.
6. Once connected to the room list, one player creates a match with **Y** and the others join it (**X** refreshes the list). Hold **ZR** in the room list to leave.

If you change **Room** in **F1 > Network** to **Join**, the radio skips the host/join question and uses the invitation you pasted with **Paste invitation**.

---

## Common problems

- **"This is not your internet address, it belongs to a home network or a VPN." or "Your provider or VPN shares this address..."**: The address you entered is a local/VPN address (`10.`, `172.16.` to `172.31.`, `192.168.`) or a shared CGNAT address (`100.64.` to `100.127.`). It only works for **Copy invitation for: My home**. If your internet provider uses CGNAT, use [Steam or Epic](multiplayer-steam-epic.md) or let another friend host.
- **"No invitation was made, the address or the port cannot be used."**: Check both **Internet address** and **Port** in **F1 > Network**. The port must be from `1024` to `65535`, and cannot be `35000` or `49152`.
- **Friends stay on "Looking for the host..." and cannot connect:**
  - Make sure any VPN is turned off on the host PC.
  - Confirm the router's WAN IPv4 address matches a "what is my IP" check (no CGNAT, and if you have two routers, both forward the UDP port).
  - Confirm the router rule forwards **UDP** (not TCP) port `28472` (or your chosen port) to the host PC's current local IPv4 address.
  - On Windows, check **Windows Defender Firewall with Advanced Security > Inbound Rules**, delete any red block rules for `spr-direct-bridge`, and add the UDP `28472` allow rule for `net\direct\spr-direct-bridge.exe`.
- **"Somebody used an invitation that is no longer valid. Send a new one."**: The invitation expired (10 minutes) or its places were used up (including refusals). Copy a fresh invitation in **F1 > Network**.
- **"The room is full or too many invitations are open."**: Wait for a place to open, or close the room (hold **ZR** in the room list) and open a new one.
- **"The clipboard does not contain a valid invitation."**: Copy the full invitation from your host again with no extra text attached.
- **"Direct connection is selected, but its helper program is missing."**: Check that `net/direct/spr-direct-bridge.exe` (Windows) or `net/direct/spr-direct-bridge` (Linux) exists next to the game, or unpack the game package again.
