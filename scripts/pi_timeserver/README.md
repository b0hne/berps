# The time server on a Raspberry Pi

In the thesis runs, a Raspberry Pi 4 with chrony served the time to the boards. It had a switch port of its own, so
the time messages did not pass the loaded port of the PC.

## Set it up

1. Give the Pi's `eth0` the fixed address `10.100.1.250/24`. The test network has no DHCP server.
2. Run the setup once on the Pi, while it has internet:

   ```sh
   sudo ./pi_setup.sh --quiet
   ```

3. `pi_setup.sh` makes the Pi follow the PC's clock. **The thesis runs used the Pi's own clock instead.** For that, copy
   the settings of the thesis over the ones the script wrote:

   ```sh
   sudo cp chrony_thesis.conf /etc/chrony/chrony.conf
   ```

4. Build the firmware with `BERPS_IP_SYNC_HOST=250`. The registry rows `t-final1-*` already do this.

## Use it

On the PC:

```sh
./pi_timeserver.sh start     # start serving the time
./pi_timeserver.sh check     # ask for the time eight times: round trip and offset
./pi_timeserver.sh status
./pi_timeserver.sh stop
```

With the thesis settings, `start` takes about 40 seconds and then warns that the Pi serves from its own clock. That is
what it should do here: the script waits for the Pi to follow the PC, and with these settings it never does.

## Undo it

```sh
sudo ./pi_setup.sh --remove
sudo systemctl enable --now chrony
```

The first line removes what the setup installed and restores the old chrony settings. It leaves chrony switched off, so
the second line turns the Pi's normal clock service back on. After a setup with `--quiet`, it also turns avahi on.
