{
  nixpkgs,
  system,
  tetherModule,
}:
let
  lib = nixpkgs.lib;
  pkgs = import nixpkgs { inherit system; };
  evaluated = lib.nixosSystem {
    inherit system;
    modules = [
      tetherModule
      {
        programs.tether = {
          enable = true;
          service.enable = true;
          wifi.enable = true;
          wifi.openFirewall = true;
          bluetooth.enable = true;
          bluetooth.adapters = [
            "hci0"
            "hci1"
          ];
          extensions = [
            "firefox"
            "chromium"
            "thunderbird"
          ];
        };
      }
    ];
  };
  config = evaluated.config;
  tether = config.programs.tether.package;
  tetherdUnit = lib.findFirst (p: p.name == "tetherd-user-unit") null config.systemd.packages;
  thunderbird = config.programs.thunderbird.package;
  baseOnlyConfig =
    (lib.nixosSystem {
      inherit system;
      modules = [
        tetherModule
        { programs.tether.enable = true; }
      ];
    }).config;
  masterDisabledConfig =
    (lib.nixosSystem {
      inherit system;
      modules = [
        tetherModule
        {
          programs.tether = {
            enable = false;
            service.enable = true;
            wifi.enable = true;
            wifi.openFirewall = true;
            bluetooth.enable = true;
            bluetooth.adapters = [
              "hci0"
              "hci1"
            ];
            extensions = [
              "firefox"
              "chromium"
              "thunderbird"
            ];
          };
        }
      ];
    }).config;
  wifiOnlyConfig =
    (lib.nixosSystem {
      inherit system;
      modules = [
        tetherModule
        {
          programs.tether = {
            enable = true;
            wifi.enable = true;
          };
        }
      ];
    }).config;
  extensionOnlyConfig = (
    lib.nixosSystem {
      inherit system;
      modules = [
        tetherModule
        {
          programs.tether = {
            enable = true;
            extensions = [
              "firefox"
              "chromium"
              "thunderbird"
            ];
          };
        }
      ];
    }
  );
  extOnlyConfig = extensionOnlyConfig.config;
  hasTetherBluetoothService =
    moduleConfig:
    lib.any (lib.hasPrefix "tether-btclass@") (builtins.attrNames moduleConfig.systemd.services);
in
assert lib.elem tether config.environment.systemPackages;
assert lib.elem tether config.programs.firefox.nativeMessagingHosts.packages;
assert !config.programs.thunderbird.enable;
assert config.environment.etc ? "chromium/native-messaging-hosts/com.tether.extension.json";
assert config.environment.etc ? "opt/chrome/native-messaging-hosts/com.tether.extension.json";
assert config.services.avahi.enable;
assert config.services.avahi.openFirewall;
assert lib.elem 5134 config.networking.firewall.allowedTCPPorts;
assert !baseOnlyConfig.services.avahi.enable;
assert !lib.elem 5134 baseOnlyConfig.networking.firewall.allowedTCPPorts;
assert !baseOnlyConfig.hardware.bluetooth.enable;
assert !hasTetherBluetoothService baseOnlyConfig;
assert
  !lib.elem baseOnlyConfig.programs.tether.package baseOnlyConfig.programs.firefox.nativeMessagingHosts.packages;
assert
  !baseOnlyConfig.environment.etc ? "chromium/native-messaging-hosts/com.tether.extension.json";
assert
  !baseOnlyConfig.environment.etc ? "opt/chrome/native-messaging-hosts/com.tether.extension.json";
assert !masterDisabledConfig.services.avahi.enable;
assert !lib.elem 5134 masterDisabledConfig.networking.firewall.allowedTCPPorts;
assert !masterDisabledConfig.hardware.bluetooth.enable;
assert !hasTetherBluetoothService masterDisabledConfig;
assert wifiOnlyConfig.services.avahi.enable;
assert !wifiOnlyConfig.services.avahi.openFirewall;
assert !lib.elem 5134 wifiOnlyConfig.networking.firewall.allowedTCPPorts;
assert !extOnlyConfig.services.avahi.enable;
assert !extOnlyConfig.hardware.bluetooth.enable;
assert !extOnlyConfig.services.avahi.enable;
assert lib.elem extOnlyConfig.programs.tether.package
  extOnlyConfig.programs.firefox.nativeMessagingHosts.packages;
assert !extOnlyConfig.programs.thunderbird.enable;
assert extOnlyConfig.environment.etc ? "chromium/native-messaging-hosts/com.tether.extension.json";
assert
  extOnlyConfig.environment.etc ? "opt/chrome/native-messaging-hosts/com.tether.extension.json";
assert config.hardware.bluetooth.enable;
assert config.hardware.bluetooth.settings.General.Experimental;
assert config.systemd.services ? "tether-btclass@hci0";
assert config.systemd.services ? "tether-btclass@hci1";
assert !lib.elem tether config.systemd.packages;
assert lib.any (p: p.name == "tetherd-user-unit") config.systemd.packages;
assert lib.elem "default.target" config.systemd.user.services.tetherd.wantedBy;
assert !config.systemd.user.services.tetherd.enableDefaultPath;
assert config.systemd.user.services.tetherd.unitConfig.ConditionUser == "!@system";
assert !baseOnlyConfig.systemd.user.services ? tetherd;
assert !lib.any (p: p.name == "tetherd-user-unit") baseOnlyConfig.systemd.packages;
assert !masterDisabledConfig.systemd.user.services ? tetherd;
pkgs.runCommand "tether-module-test" { } ''
  export HOME="$TMPDIR/home"
  export MOZ_HOME="$TMPDIR/mozilla"

  # service.enable hands NixOS the package's own user unit, and nothing else
  test -f ${tetherdUnit}/lib/systemd/user/tetherd.service
  test "$(cd ${tetherdUnit} && find . -mindepth 1 | sort | tr '\n' ' ')" = \
    "./lib ./lib/systemd ./lib/systemd/user ./lib/systemd/user/tetherd.service "

  ${thunderbird}/bin/thunderbird --version

  manifest="$MOZ_HOME/native-messaging-hosts/com.tether.extension.json"
  test -L "$manifest"
  test "$(readlink "$manifest")" = \
    "${tether}/lib/mozilla/native-messaging-hosts/com.tether.extension.json"

  touch "$out"
''
