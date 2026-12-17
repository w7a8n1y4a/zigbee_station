# zigbee-station

Runs a Zigbee coordinator on ESP32-C6 and bridges APS messages between its Zigbee network and Pepeunit over MQTT.

Parameter | Implementation
-- | --
Type | gateway
Platforms | esp32c6
Contract version | v1

## Work algorithm

The Station joins Wi-Fi and starts its Zigbee coordinator. It forwards APS frames received on its network to `zigbee_event` with addressing, profile, cluster and hexadecimal payload fields. It answers supported ZCL Time attribute reads locally using the synchronized clock and `ZIGBEE_TIMEZONE_OFFSET`.

Send a JSON object to `zigbee_command`. Use `aps_send` to send an APS message to a short or group address, `permit_join` to open or close pairing, `remove_device` to remove a device by IEEE or short address, and `get_state` to request `zigbee_state`. For `aps_send`, provide `aps_payload_hex` or a `zcl` object. For `permit_join`, omit `seconds` to use the configured duration or send `0` to close pairing.

```json
{"type":"aps_send","destination":{"mode":"short","address":4660,"endpoint":1},"cluster_id":6,"aps_payload_hex":"010102"}
```

`zigbee_state` reports the coordinator and device roster. The Station publishes it on request, when the roster changes, after a successful backup, and after a minute without another update while MQTT is connected. The Station saves network keys and radio data in an encrypted backup in Unit storage. Keep the same Unit and encryption key to restore the backup to another board. A coordinator with an existing local network can start while Unit storage is unavailable. A board with blank Zigbee storage waits for a verified backup or confirmation that Unit storage is empty. A new coordinator uses the configured Zigbee channel and pairing duration. An existing coordinator starts on the channel saved in its network configuration.

`EnvUpdate` applies the pairing duration, synchronization interval, transmit defaults and time zone. Channel, child capacity and queue sizes are read when the coordinator starts. `IOTopicsUpdate` refreshes MQTT addresses while running.

## Installation

1. Create a Zigbee Station Unit in Pepeunit. Select a tag and `zigbee_station.bin` for the ESP32-C6. The firmware expects at least 4 MB of flash and configures the onboard antenna on the Seeed XIAO ESP32-C6.
2. In **Environment variables**, set `PUC_WIFI_SSID` and `PUC_WIFI_PASS`. Leave the password empty for an open network. Review the Zigbee channel and pairing duration.
3. Download `zigbee_station.bin` and the Unit's `.env` from **Installation**. Connect the board over USB. Erase its flash, then write both files. [Install esptool](https://docs.espressif.com/projects/esptool/en/latest/esp32c6/installation.html).

   Use OTA for firmware updates on a running V1 Station. Erasing the flash deletes the local Zigbee data. Before a full USB reinstall of an existing station, verify that its encrypted backup is available in Unit storage and use the same Unit credentials in the new `.env`.

   ```sh
   esptool --chip esp32c6 --port PORT --after no-reset erase-flash &&
   esptool --chip esp32c6 --port PORT --after no-reset write-flash 0x0 zigbee_station.bin &&
   esptool --chip esp32c6 --port PORT write-flash 0x1C000 .env
   ```

   Replace `PORT` with the board's serial port. The Station downloads `io_topics.yml` on its first connection.
4. Check that the Unit appears online. Send `{"type":"get_state"}` to `zigbee_command` and check `zigbee_state`.

## Environment

```json
{
  "ZIGBEE_CHANNEL": {
    "type": "int",
    "min": 11,
    "max": 26,
    "default": 20,
    "description": "Radio channel for a new Zigbee network.",
    "optional": false,
    "nullable": false
  },
  "ZIGBEE_PERMIT_JOIN_SECONDS": {
    "type": "int",
    "min": 0,
    "max": 254,
    "unit": "s",
    "default": 180,
    "description": "Default duration of the pairing window. Use 0 to keep pairing closed.",
    "optional": false,
    "nullable": false
  },
  "ZIGBEE_MAX_CHILDREN": {
    "type": "int",
    "min": 1,
    "max": 255,
    "default": 32,
    "description": "Maximum number of direct children of the coordinator.",
    "optional": false,
    "nullable": false
  },
  "ZIGBEE_TX_QUEUE_SIZE": {
    "type": "int",
    "min": 1,
    "max": 64,
    "default": 16,
    "description": "Number of pending frames from MQTT to Zigbee.",
    "optional": false,
    "nullable": false
  },
  "ZIGBEE_RX_QUEUE_SIZE": {
    "type": "int",
    "min": 1,
    "max": 128,
    "default": 32,
    "description": "Number of pending frames from Zigbee to MQTT.",
    "optional": false,
    "nullable": false
  },
  "ZIGBEE_REGISTRY_SYNC_INTERVAL": {
    "type": "int",
    "min": 1,
    "max": 86400,
    "unit": "s",
    "default": 900,
    "description": "Interval for synchronizing the coordinator backup in Unit storage.",
    "optional": false,
    "nullable": false
  },
  "ZIGBEE_DEFAULT_TX_RADIUS": {
    "type": "int",
    "min": 0,
    "max": 255,
    "default": 0,
    "description": "Maximum transmit radius in hops. Use 0 for the Zigbee stack default.",
    "optional": false,
    "nullable": false
  },
  "ZIGBEE_DEFAULT_TX_ACK": {
    "type": "bool",
    "enum": [
      false,
      true
    ],
    "default": true,
    "description": "Request APS acknowledgements by default.",
    "optional": false,
    "nullable": false
  },
  "ZIGBEE_TIMEZONE_OFFSET": {
    "type": "int",
    "min": -43200,
    "max": 50400,
    "unit": "s",
    "default": 0,
    "description": "Local offset from UTC used in replies to the ZCL Time cluster.",
    "optional": false,
    "nullable": false
  },
  "PUC_WIFI_SSID": {
    "type": "string",
    "max_length": 32,
    "example": "<SSID>",
    "description": "Wi-Fi network name.",
    "optional": false,
    "nullable": false
  },
  "PUC_WIFI_PASS": {
    "type": "string",
    "max_length": 64,
    "optional": true,
    "secret": true,
    "example": "<PASSWORD>",
    "description": "Wi-Fi password. Leave empty for an open network.",
    "nullable": false
  }
}
```

## Input

```json
{
  "zigbee_command": {
    "type": "object",
    "codec": "json",
    "qos": 0,
    "description": "Send an APS frame or manage the coordinator's Zigbee network.",
    "examples": {
      "Get network state": {
        "type": "get_state"
      },
      "Open pairing for 60 seconds": {
        "type": "permit_join",
        "seconds": 60
      },
      "Close pairing": {
        "type": "permit_join",
        "seconds": 0
      }
    },
    "fields": {
      "type": {
        "type": "string",
        "enum": [
          "aps_send",
          "permit_join",
          "remove_device",
          "get_state"
        ],
        "max_bytes": 13,
        "optional": false,
        "nullable": false
      },
      "seconds": {
        "type": "int",
        "min": 0,
        "max": 254,
        "unit": "s",
        "optional": true,
        "nullable": false
      },
      "ieee": {
        "type": "string",
        "max_bytes": 16,
        "optional": true,
        "description": "IEEE address as 16 hexadecimal digits.",
        "nullable": false
      },
      "short_address": {
        "type": "int",
        "min": 1,
        "max": 65527,
        "optional": true,
        "nullable": false
      },
      "destination": {
        "type": "object",
        "optional": true,
        "description": "Required for aps_send. Short addresses require an endpoint.",
        "fields": {
          "mode": {
            "type": "string",
            "enum": [
              "short",
              "group"
            ],
            "max_bytes": 5,
            "optional": false,
            "nullable": false
          },
          "address": {
            "type": "int",
            "min": 0,
            "max": 65535,
            "optional": false,
            "nullable": false
          },
          "endpoint": {
            "type": "int",
            "min": 0,
            "max": 255,
            "optional": true,
            "nullable": false
          }
        },
        "nullable": false,
        "extra": false
      },
      "profile_id": {
        "type": "int",
        "min": 0,
        "max": 65535,
        "optional": true,
        "nullable": false
      },
      "cluster_id": {
        "type": "int",
        "min": 0,
        "max": 65535,
        "optional": true,
        "nullable": false
      },
      "source_endpoint": {
        "type": "int",
        "min": 0,
        "max": 255,
        "optional": true,
        "nullable": false
      },
      "radius": {
        "type": "int",
        "min": 0,
        "max": 255,
        "optional": true,
        "nullable": false
      },
      "ack": {
        "type": "bool",
        "optional": true,
        "nullable": false
      },
      "aps_payload_hex": {
        "type": "string",
        "max_bytes": 510,
        "optional": true,
        "nullable": false
      },
      "zcl": {
        "type": "object",
        "optional": true,
        "fields": {
          "frame_control": {
            "type": "int",
            "min": 0,
            "max": 255,
            "optional": false,
            "nullable": false
          },
          "manufacturer_code": {
            "type": "int",
            "min": 0,
            "max": 65535,
            "optional": true,
            "nullable": false
          },
          "transaction_sequence": {
            "type": "int",
            "min": 0,
            "max": 255,
            "optional": true,
            "nullable": false
          },
          "command_id": {
            "type": "int",
            "min": 0,
            "max": 255,
            "optional": false,
            "nullable": false
          },
          "payload_hex": {
            "type": "string",
            "max_bytes": 504,
            "optional": true,
            "nullable": false
          }
        },
        "nullable": false,
        "extra": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false
  },
  "update": {
    "type": "object",
    "qos": 1,
    "description": "Update the Unit program to the specified version.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "Update"
        ],
        "optional": false,
        "nullable": false
      },
      "pu_tag_version": {
        "type": "string",
        "max_bytes": 4096,
        "optional": false,
        "nullable": false
      },
      "asset_url": {
        "type": "string",
        "max_bytes": 2048,
        "optional": false,
        "nullable": false
      },
      "asset_name": {
        "type": "string",
        "max_bytes": 4096,
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  },
  "env_update": {
    "type": "object",
    "qos": 1,
    "description": "Download and apply the current .env.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "EnvUpdate"
        ],
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  },
  "io_topics_update": {
    "type": "object",
    "qos": 1,
    "description": "Download the current io_topics.yml and update subscriptions.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "IOTopicsUpdate"
        ],
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  },
  "log_sync": {
    "type": "object",
    "qos": 1,
    "description": "Send stored logs through the log Output.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "LogSync"
        ],
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  },
  "reset": {
    "type": "object",
    "qos": 1,
    "description": "Restart the device or program.",
    "fields": {
      "command": {
        "type": "string",
        "max_bytes": 16,
        "enum": [
          "Reset"
        ],
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json"
  }
}
```

## Output

```json
{
  "zigbee_event": {
    "type": "object",
    "codec": "json",
    "qos": 0,
    "description": "APS payloads received from the Zigbee network and results of coordinator commands.",
    "fields": {
      "type": {
        "type": "string",
        "enum": [
          "aps_received",
          "permit_join",
          "remove_device",
          "tx_rejected",
          "tx_error",
          "command_rejected"
        ],
        "max_bytes": 16,
        "optional": false,
        "nullable": false
      },
      "timestamp_ms": {
        "type": "int",
        "min": 0,
        "unit": "ms",
        "optional": true,
        "nullable": false,
        "max": 9223372036854775807
      },
      "status": {
        "type": "int",
        "min": 0,
        "max": 255,
        "optional": true,
        "nullable": false
      },
      "source_address": {
        "type": "int",
        "min": 0,
        "max": 65535,
        "optional": true,
        "nullable": false
      },
      "source_ieee": {
        "type": "string",
        "max_bytes": 16,
        "optional": true,
        "nullable": false
      },
      "destination_address": {
        "type": "int",
        "min": 0,
        "max": 65535,
        "optional": true,
        "nullable": false
      },
      "source_endpoint": {
        "type": "int",
        "min": 0,
        "max": 255,
        "optional": true,
        "nullable": false
      },
      "destination_endpoint": {
        "type": "int",
        "min": 0,
        "max": 255,
        "optional": true,
        "nullable": false
      },
      "profile_id": {
        "type": "int",
        "min": 0,
        "max": 65535,
        "optional": true,
        "nullable": false
      },
      "cluster_id": {
        "type": "int",
        "min": 0,
        "max": 65535,
        "optional": true,
        "nullable": false
      },
      "aps_payload_hex": {
        "type": "string",
        "max_bytes": 510,
        "optional": true,
        "nullable": false
      },
      "data": {
        "type": "any",
        "optional": true,
        "description": "Command result or rejection details.",
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "routing": "broadcast"
  },
  "zigbee_state": {
    "type": "object",
    "codec": "json",
    "qos": 0,
    "description": "Zigbee coordinator settings and device roster for monitoring.",
    "fields": {
      "type": {
        "type": "string",
        "enum": [
          "network_state"
        ],
        "max_bytes": 13,
        "optional": false,
        "nullable": false
      },
      "version": {
        "type": "int",
        "enum": [
          3
        ],
        "optional": false,
        "nullable": false,
        "min": -9223372036854775808,
        "max": 9223372036854775807
      },
      "updated_ms": {
        "type": "int",
        "min": 0,
        "unit": "ms",
        "optional": false,
        "nullable": false,
        "max": 9223372036854775807
      },
      "network": {
        "type": "object",
        "fields": {
          "channel": {
            "type": "int",
            "min": 0,
            "max": 26,
            "optional": false,
            "nullable": false
          },
          "permit_join_seconds": {
            "type": "int",
            "min": 0,
            "max": 254,
            "unit": "s",
            "optional": false,
            "nullable": false
          },
          "pan_id": {
            "type": "int",
            "min": 0,
            "max": 65535,
            "optional": true,
            "nullable": false
          },
          "coordinator_short_address": {
            "type": "int",
            "min": 0,
            "max": 65535,
            "optional": true,
            "nullable": false
          },
          "extended_pan_id": {
            "type": "string",
            "max_bytes": 16,
            "optional": true,
            "nullable": false
          },
          "coordinator_ieee": {
            "type": "string",
            "max_bytes": 16,
            "optional": true,
            "nullable": false
          }
        },
        "optional": false,
        "nullable": false,
        "extra": false
      },
      "devices": {
        "type": "array",
        "items": {
          "type": "object",
          "extra": true,
          "fields": {
            "ieee": {
              "type": "string",
              "max_bytes": 16,
              "optional": false,
              "nullable": false
            },
            "short_address": {
              "type": "int",
              "min": 0,
              "max": 65535,
              "optional": true,
              "nullable": false
            },
            "status": {
              "type": "string",
              "max_bytes": 32,
              "optional": true,
              "nullable": false
            },
            "trusted": {
              "type": "bool",
              "optional": true,
              "nullable": false
            },
            "last_seen_ms": {
              "type": "int",
              "min": 0,
              "unit": "ms",
              "optional": true,
              "nullable": false,
              "max": 9223372036854775807
            },
            "endpoints": {
              "type": "array",
              "optional": true,
              "items": {
                "type": "object",
                "extra": true,
                "fields": {
                  "id": {
                    "type": "int",
                    "min": 0,
                    "max": 255,
                    "optional": false,
                    "nullable": false
                  },
                  "profile_id": {
                    "type": "int",
                    "min": 0,
                    "max": 65535,
                    "optional": false,
                    "nullable": false
                  },
                  "device_id": {
                    "type": "int",
                    "min": 0,
                    "max": 65535,
                    "optional": false,
                    "nullable": false
                  },
                  "device_version": {
                    "type": "int",
                    "min": 0,
                    "max": 255,
                    "optional": false,
                    "nullable": false
                  },
                  "input_clusters": {
                    "type": "array",
                    "items": {
                      "type": "int",
                      "min": 0,
                      "max": 65535,
                      "optional": false,
                      "nullable": false
                    },
                    "optional": false,
                    "nullable": false
                  },
                  "output_clusters": {
                    "type": "array",
                    "items": {
                      "type": "int",
                      "min": 0,
                      "max": 65535,
                      "optional": false,
                      "nullable": false
                    },
                    "optional": false,
                    "nullable": false
                  }
                },
                "optional": false,
                "nullable": false
              },
              "nullable": false
            }
          },
          "optional": false,
          "nullable": false
        },
        "optional": false,
        "nullable": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "routing": "broadcast"
  },
  "state": {
    "type": "object",
    "description": "Report the program version and system state.",
    "fields": {
      "pu_tag_version": {
        "type": "string",
        "max_bytes": 4096,
        "optional": false,
        "nullable": false
      },
      "time": {
        "type": "object",
        "optional": true,
        "fields": {
          "uptime": {
            "type": "int",
            "min": 0,
            "unit": "ms",
            "optional": true,
            "description": "Time elapsed since the Unit client initialized.",
            "nullable": false,
            "max": 9223372036854775807
          },
          "current_datetime": {
            "type": "int",
            "min": 0,
            "unit": "ms",
            "optional": true,
            "description": "Current device time in milliseconds since the Unix epoch.",
            "nullable": false,
            "max": 9223372036854775807
          }
        },
        "nullable": false,
        "extra": false
      },
      "memory": {
        "type": "object",
        "optional": true,
        "fields": {
          "ram_free": {
            "type": "int",
            "min": 0,
            "unit": "By",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          },
          "ram_size": {
            "type": "int",
            "min": 0,
            "unit": "By",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          },
          "flash_free": {
            "type": "int",
            "min": 0,
            "unit": "By",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          },
          "flash_size": {
            "type": "int",
            "min": 0,
            "unit": "By",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          }
        },
        "nullable": false,
        "extra": false
      },
      "network": {
        "type": "object",
        "optional": true,
        "fields": {
          "ip": {
            "type": "string",
            "max_bytes": 45,
            "optional": true,
            "nullable": false
          },
          "netmask": {
            "type": "string",
            "max_bytes": 45,
            "optional": true,
            "nullable": false
          },
          "gateway": {
            "type": "string",
            "max_bytes": 45,
            "optional": true,
            "nullable": false
          }
        },
        "nullable": false,
        "extra": false
      },
      "cpu": {
        "type": "object",
        "optional": true,
        "fields": {
          "frequency": {
            "type": "int",
            "min": 0,
            "unit": "Hz",
            "optional": true,
            "nullable": false,
            "max": 9223372036854775807
          },
          "cores": {
            "type": "int",
            "min": 1,
            "optional": true,
            "description": "Number of logical CPU cores.",
            "nullable": false,
            "max": 9223372036854775807
          }
        },
        "nullable": false,
        "extra": false
      }
    },
    "optional": false,
    "nullable": false,
    "extra": false,
    "codec": "json",
    "qos": 0,
    "routing": "broadcast"
  },
  "log": {
    "type": "array",
    "description": "Send a batch of log entries.",
    "min_items": 1,
    "items": {
      "type": "object",
      "fields": {
        "level": {
          "type": "string",
          "max_bytes": 16,
          "enum": [
            "Debug",
            "Info",
            "Warning",
            "Error",
            "Critical"
          ],
          "optional": false,
          "nullable": false
        },
        "text": {
          "type": "string",
          "max_bytes": 4096,
          "optional": false,
          "nullable": false
        },
        "create_datetime": {
          "type": "string",
          "max_bytes": 64,
          "optional": true,
          "nullable": false
        }
      },
      "optional": false,
      "nullable": false,
      "extra": false
    },
    "optional": false,
    "nullable": false,
    "codec": "json",
    "qos": 0,
    "routing": "broadcast"
  }
}
```
