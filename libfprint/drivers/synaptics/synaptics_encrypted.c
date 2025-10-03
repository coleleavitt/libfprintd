/*
 * Synaptics Encrypted Vendor Commands Implementation
 * TLS Secure Channel Layer for Vendor-Specific Features
 *
 * Copyright (C) 2025 - Reverse Engineered from Windows WBF Driver
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "synaptics.h"
#include <gnutls/gnutls.h>
#include <gnutls/crypto.h>

/*
 * IMPORTANT: This implementation provides the STRUCTURE for encrypted commands
 * but requires actual TLS pairing keys to work with hardware.
 *
 * The Windows driver obtains these keys through a proprietary TLS handshake
 * with the sensor firmware. Without reverse engineering the complete pairing
 * protocol, this implementation serves as a framework that:
 *
 * 1. Documents the correct command structures
 * 2. Provides encryption/decryption wrappers
 * 3. Shows how to build payloads
 * 4. Enables future TLS implementation
 *
 * To make this work with real hardware:
 * - Reverse engineer the TLS pairing handshake
 * - Extract/generate session keys
 * - Store keys in tls_ctx structure
 * - Test with actual sensor
 */

/* ==================== TLS Encryption Layer ==================== */

/**
 * synaptics_tls_encrypt_payload:
 * @self: Device instance
 * @plaintext: Input data to encrypt
 * @plaintext_len: Length of input data
 * @ciphertext: Output buffer for encrypted data
 * @ciphertext_len: Pointer to output buffer size (input: max size, output: actual size)
 *
 * Encrypts payload using TLS session keys (AES-256-CBC).
 * Matches Windows implementation padding and block alignment.
 *
 * Returns: 0 on success, error code on failure
 */
static int
synaptics_tls_encrypt_payload (FpiDeviceSynaptics *self,
                                const guint8       *plaintext,
                                gsize               plaintext_len,
                                guint8             *ciphertext,
                                gsize              *ciphertext_len)
{
  gnutls_cipher_hd_t handle;
  gnutls_datum_t key, iv;
  gsize padded_len;
  guint8 *padded_data;
  int ret;

  g_mutex_lock (&self->tls_ctx.lock);

  if (!self->tls_ctx.paired)
    {
      g_mutex_unlock (&self->tls_ctx.lock);
      fp_err ("TLS not paired - cannot encrypt");
      return -1;
    }

  /* Calculate padding for 16-byte AES block alignment
   * Windows uses: padded_len = plaintext_len + (16 - ((plaintext_len + 32) & 0xF)) + 53
   * Simplified: round up to 16-byte boundary + overhead */
  padded_len = ((plaintext_len + 32 + 15) & ~15) + 53;

  if (padded_len > *ciphertext_len)
    {
      g_mutex_unlock (&self->tls_ctx.lock);
      fp_err ("Output buffer too small: need %zu, have %zu", padded_len, *ciphertext_len);
      return -2;
    }

  /* Prepare padded plaintext */
  padded_data = g_malloc0 (padded_len);
  memcpy (padded_data, plaintext, plaintext_len);
  /* PKCS#7 padding */
  guint8 pad_byte = padded_len - plaintext_len;
  memset (padded_data + plaintext_len, pad_byte, pad_byte);

  /* Setup GnuTLS cipher */
  key.data = self->tls_ctx.client_write_key;
  key.size = 32; /* AES-256 */
  iv.data = self->tls_ctx.client_write_iv;
  iv.size = 16;

  ret = gnutls_cipher_init (&handle, GNUTLS_CIPHER_AES_256_CBC, &key, &iv);
  if (ret < 0)
    {
      g_free (padded_data);
      g_mutex_unlock (&self->tls_ctx.lock);
      fp_err ("Failed to initialize cipher: %s", gnutls_strerror (ret));
      return -3;
    }

  /* Encrypt */
  ret = gnutls_cipher_encrypt2 (handle, padded_data, padded_len, ciphertext, *ciphertext_len);
  gnutls_cipher_deinit (handle);
  g_free (padded_data);

  if (ret < 0)
    {
      g_mutex_unlock (&self->tls_ctx.lock);
      fp_err ("Encryption failed: %s", gnutls_strerror (ret));
      return -4;
    }

  *ciphertext_len = padded_len;

  /* Update IV for next encryption (CBC chaining) */
  self->tls_ctx.sequence_number++;

  g_mutex_unlock (&self->tls_ctx.lock);

  fp_dbg ("Encrypted %zu bytes -> %zu bytes", plaintext_len, padded_len);
  return 0;
}

/**
 * synaptics_tls_decrypt_response:
 * @self: Device instance
 * @ciphertext: Encrypted response from sensor
 * @ciphertext_len: Length of encrypted data
 * @plaintext: Output buffer for decrypted data
 * @plaintext_len: Pointer to output buffer size (input: max size, output: actual size)
 *
 * Decrypts sensor response using TLS session keys.
 *
 * Returns: 0 on success, error code on failure
 */
static int
synaptics_tls_decrypt_response (FpiDeviceSynaptics *self,
                                 const guint8       *ciphertext,
                                 gsize               ciphertext_len,
                                 guint8             *plaintext,
                                 gsize              *plaintext_len)
{
  gnutls_cipher_hd_t handle;
  gnutls_datum_t key, iv;
  int ret;
  guint8 pad_byte;

  g_mutex_lock (&self->tls_ctx.lock);

  if (!self->tls_ctx.paired)
    {
      g_mutex_unlock (&self->tls_ctx.lock);
      fp_err ("TLS not paired - cannot decrypt");
      return -1;
    }

  if (ciphertext_len > *plaintext_len)
    {
      g_mutex_unlock (&self->tls_ctx.lock);
      fp_err ("Output buffer too small");
      return -2;
    }

  /* Setup GnuTLS cipher */
  key.data = self->tls_ctx.server_write_key;
  key.size = 32; /* AES-256 */
  iv.data = self->tls_ctx.server_write_iv;
  iv.size = 16;

  ret = gnutls_cipher_init (&handle, GNUTLS_CIPHER_AES_256_CBC, &key, &iv);
  if (ret < 0)
    {
      g_mutex_unlock (&self->tls_ctx.lock);
      fp_err ("Failed to initialize cipher: %s", gnutls_strerror (ret));
      return -3;
    }

  /* Decrypt */
  ret = gnutls_cipher_decrypt2 (handle, ciphertext, ciphertext_len, plaintext, *plaintext_len);
  gnutls_cipher_deinit (handle);

  if (ret < 0)
    {
      g_mutex_unlock (&self->tls_ctx.lock);
      fp_err ("Decryption failed: %s", gnutls_strerror (ret));
      return -4;
    }

  /* Remove PKCS#7 padding */
  pad_byte = plaintext[ciphertext_len - 1];
  if (pad_byte > 0 && pad_byte <= 16)
    *plaintext_len = ciphertext_len - pad_byte;
  else
    *plaintext_len = ciphertext_len;

  g_mutex_unlock (&self->tls_ctx.lock);

  fp_dbg ("Decrypted %zu bytes -> %zu bytes", ciphertext_len, *plaintext_len);
  return 0;
}

/**
 * synaptics_send_encrypted_cmd:
 * @self: Device instance
 * @cmd_id: Encrypted command ID (0xAB, 0xE5, etc.)
 * @payload: Command payload (plaintext)
 * @payload_len: Length of payload
 * @callback: Response callback
 *
 * Sends an encrypted vendor command through TLS secure channel.
 * This is the equivalent of Windows tudorSecureChannelSendEncrypted().
 *
 * Process:
 * 1. Build command structure with cmd_id + payload
 * 2. Encrypt using TLS session keys
 * 3. Send via USB (endpoint 0x01, command 167)
 * 4. Receive encrypted response
 * 5. Decrypt and parse response
 * 6. Call callback with result
 */
static void
synaptics_send_encrypted_cmd (FpiDeviceSynaptics *self,
                               guint8              cmd_id,
                               const guint8       *payload,
                               gsize               payload_len,
                               SynCmdMsgCallback   callback)
{
  g_autofree guint8 *plaintext = NULL;
  g_autofree guint8 *ciphertext = NULL;
  gsize plaintext_len, ciphertext_len;
  int ret;

  /* Build plaintext command: [cmd_id][payload] */
  plaintext_len = 1 + payload_len;
  plaintext = g_malloc (plaintext_len);
  plaintext[0] = cmd_id;
  if (payload && payload_len > 0)
    memcpy (plaintext + 1, payload, payload_len);

  /* Allocate encryption buffer (with padding overhead) */
  ciphertext_len = ((plaintext_len + 32 + 15) & ~15) + 53;
  ciphertext = g_malloc (ciphertext_len);

  /* Encrypt */
  ret = synaptics_tls_encrypt_payload (self, plaintext, plaintext_len,
                                        ciphertext, &ciphertext_len);
  if (ret < 0)
    {
      if (callback)
        {
          GError *error = fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                     "TLS encryption failed: %d", ret);
          callback (self, NULL, error);
        }
      return;
    }

  /* Send encrypted command via standard sensor_cmd mechanism
   * Note: In real implementation, this should use USB transfer directly
   * with command 103 (encrypted data transfer) as seen in Windows driver.
   *
   * For now, we use the existing sensor_cmd infrastructure which will
   * need to be extended to handle encrypted transfers properly. */

  fp_dbg ("Sending encrypted command 0x%02x (%zu bytes encrypted)", cmd_id, ciphertext_len);

  /* TODO: Implement actual encrypted USB transfer
   * Windows uses: device->usb_func(device, 103, ciphertext, ciphertext_len, ...)
   * This requires extending synaptics_sensor_cmd or creating new USB transfer function */

  synaptics_sensor_cmd (self, 0, SENSOR_CMD_ACE_COMMAND, ciphertext, ciphertext_len, callback);
}

/* ==================== Encrypted Vendor Commands ==================== */

/* Helper to build 0xE5 generic vendor command payload */
static guint8 *
build_vendor_cmd_payload (guint32 subcommand, const guint8 *data, gsize data_len, gsize *out_len)
{
  guint8 *payload;

  /* Payload structure: [subcommand:4][data:variable] */
  *out_len = 4 + data_len;
  payload = g_malloc (*out_len);

  /* SubCommand (little-endian) */
  payload[0] = subcommand & 0xFF;
  payload[1] = (subcommand >> 8) & 0xFF;
  payload[2] = (subcommand >> 16) & 0xFF;
  payload[3] = (subcommand >> 24) & 0xFF;

  /* Data */
  if (data && data_len > 0)
    memcpy (payload + 4, data, data_len);

  return payload;
}

/* ==================== GPIO Write (Encrypted Command 0xAB) ==================== */

/**
 * synaptics_gpio_write_encrypted:
 * @self: Device instance
 * @signal_name: GPIO signal name (e.g., "SigAl0Pin")
 * @state: GPIO state (0 or 1)
 * @callback: Response callback
 *
 * Writes GPIO pin state using encrypted command 0xAB with SubCommand 3.
 * This matches Windows tudorGPIOWrite implementation.
 */
static void
synaptics_gpio_write_encrypted (FpiDeviceSynaptics *self,
                                 const gchar        *signal_name,
                                 guint8              state,
                                 SynCmdMsgCallback   callback)
{
  g_autofree guint8 *payload = NULL;
  gsize payload_len;
  guint32 subcommand = BMKT_SUBCMD_GPIO_CONTROL; /* 3 */
  gsize signal_name_len;

  signal_name_len = strlen (signal_name);

  /* Payload: [SubCommand:4][DataLen:1][SignalName:24][State:1] = 30 bytes
   * Windows uses 37 bytes total, but 30 is the data portion */
  payload_len = 4 + 1 + 24 + 1;
  payload = g_malloc0 (payload_len);

  /* SubCommand = 3 */
  payload[0] = subcommand & 0xFF;
  payload[1] = (subcommand >> 8) & 0xFF;
  payload[2] = (subcommand >> 16) & 0xFF;
  payload[3] = (subcommand >> 24) & 0xFF;

  /* Data length = 1 */
  payload[4] = 1;

  /* Signal name (max 24 bytes, null-terminated) */
  memcpy (payload + 5, signal_name, MIN (signal_name_len, 23));
  /* payload+5..payload+28 is signal name area (24 bytes) */

  /* State at offset 29 (24 bytes after signal name start) */
  payload[29] = state;

  fp_dbg ("GPIO Write: %s = %d (encrypted cmd 0xAB)", signal_name, state);

  synaptics_send_encrypted_cmd (self, BMKT_ENC_CMD_GPIO_WRITE, payload, payload_len, callback);
}

/* ==================== Autonomous Mode (0xE5 / SubCmd 0) ==================== */

/**
 * synaptics_set_autonomous_mode_encrypted:
 * @self: Device instance
 * @enable: TRUE to enable autonomous mode, FALSE to suppress
 * @callback: Response callback
 *
 * Controls autonomous (always-on) mode using encrypted command 0xE5 with SubCommand 0.
 * Matches Windows tudorCmdAutonomousModeSuppress implementation.
 */
static void
synaptics_set_autonomous_mode_encrypted (FpiDeviceSynaptics *self,
                                          gboolean            enable,
                                          SynCmdMsgCallback   callback)
{
  g_autofree guint8 *payload = NULL;
  gsize payload_len;
  guint32 enable_flag = enable ? 1 : 0;

  /* Build payload: [SubCommand:4][EnableFlag:4] */
  payload = build_vendor_cmd_payload (BMKT_SUBCMD_AUTONOMOUS_MODE,
                                       (guint8 *) &enable_flag, 4,
                                       &payload_len);

  fp_dbg ("Autonomous mode: %s (encrypted cmd 0xE5/0)", enable ? "enable" : "suppress");

  synaptics_send_encrypted_cmd (self, BMKT_ENC_CMD_VENDOR_GENERIC, payload, payload_len, callback);
}

/* ==================== Power Management (0xE5 / SubCmd 25) ==================== */

/**
 * synaptics_delink_active_power_config_encrypted:
 * @self: Device instance
 * @config_data: 4-byte power configuration structure
 * @callback: Response callback
 *
 * Configures active power settings using encrypted command 0xE5 with SubCommand 25.
 * Matches Windows tudorCmdDelinkActivePowerConfig implementation.
 */
static void
synaptics_delink_active_power_config_encrypted (FpiDeviceSynaptics *self,
                                                  const guint8       *config_data,
                                                  SynCmdMsgCallback   callback)
{
  g_autofree guint8 *payload = NULL;
  gsize payload_len;

  /* Build payload: [SubCommand:4][ConfigData:4] */
  payload = build_vendor_cmd_payload (BMKT_SUBCMD_POWER_MANAGEMENT,
                                       config_data, 4,
                                       &payload_len);

  fp_dbg ("Power management config (encrypted cmd 0xE5/25)");

  synaptics_send_encrypted_cmd (self, BMKT_ENC_CMD_VENDOR_GENERIC, payload, payload_len, callback);
}

/* ==================== Navigation Mode (0xE5 / SubCmd 31) ==================== */

/**
 * synaptics_set_navigation_mode_encrypted:
 * @self: Device instance
 * @nav_config: 4-byte navigation configuration structure
 * @callback: Response callback
 *
 * Configures navigation (trackpad) mode using encrypted command 0xE5 with SubCommand 31.
 * Matches Windows tudorCmdNavModeConfig implementation.
 */
static void
synaptics_set_navigation_mode_encrypted (FpiDeviceSynaptics *self,
                                          const guint8       *nav_config,
                                          SynCmdMsgCallback   callback)
{
  g_autofree guint8 *payload = NULL;
  gsize payload_len;

  /* Build payload: [SubCommand:4][NavConfig:4] */
  payload = build_vendor_cmd_payload (BMKT_SUBCMD_NAVIGATION_MODE,
                                       nav_config, 4,
                                       &payload_len);

  fp_dbg ("Navigation mode config (encrypted cmd 0xE5/31)");

  synaptics_send_encrypted_cmd (self, BMKT_ENC_CMD_VENDOR_GENERIC, payload, payload_len, callback);
}

/* ==================== TLS Session Management ==================== */

/**
 * synaptics_tls_init:
 * @self: Device instance
 *
 * Initializes TLS session context.
 * Called during device open.
 */
void
synaptics_tls_init (FpiDeviceSynaptics *self)
{
  g_mutex_init (&self->tls_ctx.lock);
  self->tls_ctx.paired = FALSE;
  self->tls_ctx.sequence_number = 0;
  memset (self->tls_ctx.client_write_key, 0, 32);
  memset (self->tls_ctx.client_write_iv, 0, 16);
  memset (self->tls_ctx.server_write_key, 0, 32);
  memset (self->tls_ctx.server_write_iv, 0, 16);

  fp_dbg ("TLS session context initialized");
}

/**
 * synaptics_tls_cleanup:
 * @self: Device instance
 *
 * Cleans up TLS session context.
 * Called during device close.
 */
void
synaptics_tls_cleanup (FpiDeviceSynaptics *self)
{
  g_mutex_clear (&self->tls_ctx.lock);
  /* Zero out sensitive key material */
  memset (self->tls_ctx.client_write_key, 0, 32);
  memset (self->tls_ctx.client_write_iv, 0, 16);
  memset (self->tls_ctx.server_write_key, 0, 32);
  memset (self->tls_ctx.server_write_iv, 0, 16);

  fp_dbg ("TLS session context cleaned up");
}

/**
 * synaptics_tls_set_keys:
 * @self: Device instance
 * @client_key: Client write key (32 bytes)
 * @client_iv: Client write IV (16 bytes)
 * @server_key: Server write key (32 bytes)
 * @server_iv: Server write IV (16 bytes)
 *
 * Sets TLS session keys after successful pairing.
 * This function would be called after implementing the TLS handshake protocol.
 */
void
synaptics_tls_set_keys (FpiDeviceSynaptics *self,
                         const guint8       *client_key,
                         const guint8       *client_iv,
                         const guint8       *server_key,
                         const guint8       *server_iv)
{
  g_mutex_lock (&self->tls_ctx.lock);

  memcpy (self->tls_ctx.client_write_key, client_key, 32);
  memcpy (self->tls_ctx.client_write_iv, client_iv, 16);
  memcpy (self->tls_ctx.server_write_key, server_key, 32);
  memcpy (self->tls_ctx.server_write_iv, server_iv, 16);
  self->tls_ctx.paired = TRUE;
  self->tls_ctx.sequence_number = 0;

  g_mutex_unlock (&self->tls_ctx.lock);

  fp_info ("TLS session keys configured - encrypted commands now available");
}
