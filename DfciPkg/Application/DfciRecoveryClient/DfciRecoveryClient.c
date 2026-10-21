/** @file
  Standalone UEFI Shell client for exercising the DFCI recovery wire protocol.

  This application intentionally does not use DFCI protocols, settings providers,
  enrolled identities, or packet application services.

  Copyright (C) Microsoft Corporation. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Guid/DfciIdentityAndAuthManagerVariables.h>
#include <Guid/HttpTlsCipherList.h>
#include <Guid/ImageAuthentication.h>
#include <Guid/TlsAuthentication.h>
#include <IndustryStandard/Http11.h>
#include <Protocol/BootManagerPolicy.h>
#include <Protocol/Http.h>
#include <Protocol/Ip4Config2.h>
#include <Protocol/ServiceBinding.h>

#include <Library/BaseCryptLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/HttpLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/NetLib.h>
#include <Library/PrintLib.h>
#include <Library/ShellLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Guid/MsNetworkCtlGuid.h>

#define APP_VERSION                    "1.0.0"
#define HTTP_TIMEOUT_MS                90000
#define MAX_BOOTSTRAP_PASSES            5
#define MAX_RESPONSE_SIZE              (1024 * 1024)
#define MAX_BOOTSTRAP_PACKET_SIZE      (24 * 1024)
#define MAX_SETTING_VALUE_SIZE         (16 * 1024)
#define TLS_ECDHE_RSA_AES_256_GCM      0xC030
#define TLS_ECDHE_RSA_AES_128_GCM      0xC02F
#define TLS_ECDHE_RSA_AES_256_CBC      0xC028
#define TLS_ECDHE_RSA_AES_128_CBC      0xC027

#define RECOVERY_URL_ID                "Dfci.RecoveryUrl.String"
#define BOOTSTRAP_URL_ID               "Dfci.RecoveryBootstrapUrl.String"
#define HTTPS_CERT_ID                  "Dfci.HttpsCert.Binary"
#define REGISTRATION_ID_ID             "Dfci.RegistrationId.String"
#define TENANT_ID_ID                   "Dfci.TenantId.String"

STATIC CONST SHELL_PARAM_ITEM  mParamList[] = {
  { L"--config",                TypeValue },
  { L"--bootstrap-url",         TypeValue },
  { L"--recovery-url",          TypeValue },
  { L"--tenant-id",             TypeValue },
  { L"--registration-id",       TypeValue },
  { L"--manufacturer",          TypeValue },
  { L"--model",                 TypeValue },
  { L"--serial-number",         TypeValue },
  { L"--owner-cert-thumbprint", TypeValue },
  { L"--https-thumbprint",      TypeValue },
  { L"--https-ca-cert",         TypeValue },
  { L"--tls-version",           TypeValue },
  { L"--tls-ciphers",           TypeValue },
  { L"--output-dir",            TypeValue },
  { L"--timeout",               TypeValue },
  { L"--help",                  TypeFlag  },
  { L"-?",                      TypeFlag  },
  { NULL,                        TypeMax   }
};

STATIC
VOID
LogMessage (
  IN CONST CHAR8  *Level,
  IN CONST CHAR8  *Format,
  ...
  );

//
// Start the network stack. The platform's network drivers stay dormant until
// gMsNetworkDelayProtocolGuid exists AND controllers are reconnected.
// BootManagerPolicy ConnectDeviceClass(Network) does both, but only when the
// guard protocol is not yet installed; installing the guard first makes it
// skip ConnectAll and leaves the network unstarted.
//
STATIC
EFI_STATUS
StartNetworking (
  VOID
  )
{
  EFI_BOOT_MANAGER_POLICY_PROTOCOL  *BootPolicy;
  EFI_HANDLE                        GuardHandle;
  EFI_HANDLE                        *Handles;
  UINTN                             HandleCount;
  UINTN                             Index;
  VOID                              *Interface;
  EFI_STATUS                        Status;

  Status = gBS->LocateProtocol (&gEfiBootManagerPolicyProtocolGuid, NULL, (VOID **)&BootPolicy);
  if (!EFI_ERROR (Status)) {
    Status = BootPolicy->ConnectDeviceClass (BootPolicy, &gEfiBootManagerPolicyNetworkGuid);
    LogMessage (EFI_ERROR (Status) ? "WARN" : "INFO", "network.connect method=boot_manager_policy status=%r", Status);
    return Status;
  }

  LogMessage ("WARN", "network.connect boot_manager_policy_unavailable status=%r; connecting manually", Status);
  Status = gBS->LocateProtocol (&gMsNetworkDelayProtocolGuid, NULL, &Interface);
  if (Status == EFI_NOT_FOUND) {
    GuardHandle = NULL;
    Status      = gBS->InstallProtocolInterface (&GuardHandle, &gMsNetworkDelayProtocolGuid, EFI_NATIVE_INTERFACE, NULL);
    LogMessage (EFI_ERROR (Status) ? "ERROR" : "INFO", "network.delay_guard.install status=%r", Status);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  Status = gBS->LocateHandleBuffer (AllHandles, NULL, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "network.connect method=manual status=%r", Status);
    return Status;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    gBS->ConnectController (Handles[Index], NULL, NULL, TRUE);
  }

  FreePool (Handles);
  LogMessage ("INFO", "network.connect method=manual handles=%u", HandleCount);
  return EFI_SUCCESS;
}





typedef struct {
  CHAR8   *BootstrapUrl;
  CHAR8   *RecoveryUrl;
  CHAR8   *TenantId;
  CHAR8   *RegistrationId;
  CHAR8   *Manufacturer;
  CHAR8   *Model;
  CHAR8   *SerialNumber;
  CHAR8   *OwnerThumbprint;
  CHAR8   *HttpsThumbprint;
  CHAR16  *HttpsCaCert;
  CHAR16  *OutputDir;
  CHAR8   *TlsVersion;
  CHAR8   *TlsCiphers;
  UINT32  TimeoutMs;
  UINT16  *CipherIds;
  UINTN   CipherCount;
  //
  // HTTPS CA certificate installed immediately before the recovery request.
  // Seeded from --https-ca-cert/https_ca_cert and replaced by bootstrap
  // Dfci.HttpsCert.Binary when present.
  //
  UINT8        *HttpsCaCertData;
  UINTN        HttpsCaCertDataSize;
  CONST CHAR8  *HttpsCaCertSource;
} CLIENT_CONFIG;

typedef struct {
  EFI_SERVICE_BINDING_PROTOCOL  *ServiceBinding;
  EFI_HANDLE                    ChildHandle;
  EFI_HTTP_PROTOCOL             *Http;
  EFI_HTTPv4_ACCESS_POINT       IPv4Node;
  EFI_HTTP_CONFIG_DATA          HttpConfig;
} HTTP_SESSION;

typedef struct {
  EFI_HTTP_STATUS_CODE  StatusCode;
  EFI_HTTP_HEADER       *Headers;
  UINTN                 HeaderCount;
  UINT8                 *Body;
  UINTN                 BodySize;
} HTTP_RESPONSE;

typedef struct {
  VOID    *Data;
  UINTN   Size;
  UINT32  Attributes;
  BOOLEAN Captured;
  BOOLEAN Present;
} SAVED_VARIABLE;

STATIC SHELL_FILE_HANDLE  mLogFile;
STATIC UINTN              mLogSequence;
STATIC UINTN              mHttpRequestSequence;

STATIC
UINTN
HttpStatusCodeForLog (
  IN EFI_HTTP_STATUS_CODE  StatusCode
  )
{
  STATIC CONST struct {
    EFI_HTTP_STATUS_CODE  Status;
    UINTN                 Code;
  } StatusCodes[] = {
    { HTTP_STATUS_100_CONTINUE,                  100 },
    { HTTP_STATUS_101_SWITCHING_PROTOCOLS,       101 },
    { HTTP_STATUS_200_OK,                        200 },
    { HTTP_STATUS_201_CREATED,                   201 },
    { HTTP_STATUS_202_ACCEPTED,                  202 },
    { HTTP_STATUS_203_NON_AUTHORITATIVE_INFORMATION, 203 },
    { HTTP_STATUS_204_NO_CONTENT,                204 },
    { HTTP_STATUS_205_RESET_CONTENT,             205 },
    { HTTP_STATUS_206_PARTIAL_CONTENT,           206 },
    { HTTP_STATUS_300_MULTIPLE_CHOICES,          300 },
    { HTTP_STATUS_301_MOVED_PERMANENTLY,         301 },
    { HTTP_STATUS_302_FOUND,                     302 },
    { HTTP_STATUS_303_SEE_OTHER,                 303 },
    { HTTP_STATUS_304_NOT_MODIFIED,              304 },
    { HTTP_STATUS_305_USE_PROXY,                 305 },
    { HTTP_STATUS_307_TEMPORARY_REDIRECT,         307 },
    { HTTP_STATUS_308_PERMANENT_REDIRECT,         308 },
    { HTTP_STATUS_400_BAD_REQUEST,               400 },
    { HTTP_STATUS_401_UNAUTHORIZED,              401 },
    { HTTP_STATUS_402_PAYMENT_REQUIRED,          402 },
    { HTTP_STATUS_403_FORBIDDEN,                 403 },
    { HTTP_STATUS_404_NOT_FOUND,                 404 },
    { HTTP_STATUS_405_METHOD_NOT_ALLOWED,        405 },
    { HTTP_STATUS_406_NOT_ACCEPTABLE,            406 },
    { HTTP_STATUS_407_PROXY_AUTHENTICATION_REQUIRED, 407 },
    { HTTP_STATUS_408_REQUEST_TIME_OUT,          408 },
    { HTTP_STATUS_409_CONFLICT,                  409 },
    { HTTP_STATUS_410_GONE,                      410 },
    { HTTP_STATUS_411_LENGTH_REQUIRED,           411 },
    { HTTP_STATUS_412_PRECONDITION_FAILED,       412 },
    { HTTP_STATUS_413_REQUEST_ENTITY_TOO_LARGE,  413 },
    { HTTP_STATUS_414_REQUEST_URI_TOO_LARGE,     414 },
    { HTTP_STATUS_415_UNSUPPORTED_MEDIA_TYPE,    415 },
    { HTTP_STATUS_416_REQUESTED_RANGE_NOT_SATISFIED, 416 },
    { HTTP_STATUS_417_EXPECTATION_FAILED,        417 },
    { HTTP_STATUS_429_TOO_MANY_REQUESTS,         429 },
    { HTTP_STATUS_500_INTERNAL_SERVER_ERROR,     500 },
    { HTTP_STATUS_501_NOT_IMPLEMENTED,           501 },
    { HTTP_STATUS_502_BAD_GATEWAY,               502 },
    { HTTP_STATUS_503_SERVICE_UNAVAILABLE,       503 },
    { HTTP_STATUS_504_GATEWAY_TIME_OUT,          504 },
    { HTTP_STATUS_505_HTTP_VERSION_NOT_SUPPORTED, 505 }
  };
  UINTN  Index;

  for (Index = 0; Index < ARRAY_SIZE (StatusCodes); Index++) {
    if (StatusCodes[Index].Status == StatusCode) {
      return StatusCodes[Index].Code;
    }
  }

  // Zero denotes an unavailable or unsupported HTTP status, not a wire code.
  return 0;
}

STATIC
CHAR8 *
JsonEscapeString (
  IN CONST CHAR8  *Value
  )
{
  CHAR8  *Escaped;
  CHAR8  *Output;
  UINTN  Length;

  Length  = AsciiStrLen (Value);
  Escaped = AllocateZeroPool ((Length * 6) + 1);
  if (Escaped == NULL) {
    return NULL;
  }

  Output = Escaped;
  while (*Value != '\0') {
    switch (*Value) {
      case '"':
        *Output++ = '\\';
        *Output++ = '"';
        break;
      case '\\':
        *Output++ = '\\';
        *Output++ = '\\';
        break;
      case '\b':
        *Output++ = '\\';
        *Output++ = 'b';
        break;
      case '\f':
        *Output++ = '\\';
        *Output++ = 'f';
        break;
      case '\n':
        *Output++ = '\\';
        *Output++ = 'n';
        break;
      case '\r':
        *Output++ = '\\';
        *Output++ = 'r';
        break;
      case '\t':
        *Output++ = '\\';
        *Output++ = 't';
        break;
      default:
        if ((UINT8)*Value < 0x20) {
          AsciiSPrint (Output, 7, "\\u%04x", (UINT8)*Value);
          Output += 6;
        } else {
          *Output++ = *Value;
        }

        break;
    }

    Value++;
  }

  return Escaped;
}

STATIC
VOID
LogMessage (
  IN CONST CHAR8  *Level,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  CHAR8    Message[2048];
  CHAR8    Event[96];
  CHAR8    *EventEnd;
  CHAR8    *EscapedEvent;
  CHAR8    *EscapedMessage;
  CHAR8    *Line;
  UINTN    EventLength;
  UINTN    LineSize;
  UINTN    Size;

  VA_START (Marker, Format);
  AsciiVSPrint (Message, sizeof (Message), Format, Marker);
  VA_END (Marker);

  EventEnd = AsciiStrStr (Message, " ");
  EventLength = (EventEnd == NULL) ? AsciiStrLen (Message) : (UINTN)(EventEnd - Message);
  if (EventLength >= sizeof (Event)) {
    EventLength = sizeof (Event) - 1;
  }

  CopyMem (Event, Message, EventLength);
  Event[EventLength] = '\0';
  EscapedEvent       = JsonEscapeString (Event);
  EscapedMessage     = JsonEscapeString (Message);
  if ((EscapedEvent == NULL) || (EscapedMessage == NULL)) {
    AsciiPrint ("Log allocation failed: %a\r\n", Message);
    if (EscapedEvent != NULL) {
      FreePool (EscapedEvent);
    }

    if (EscapedMessage != NULL) {
      FreePool (EscapedMessage);
    }

    return;
  }

  LineSize = AsciiStrSize (EscapedEvent) + AsciiStrSize (EscapedMessage) + AsciiStrSize (Level) + 128;
  Line     = AllocateZeroPool (LineSize);
  if (Line == NULL) {
    AsciiPrint ("Log allocation failed: %a\r\n", Message);
    FreePool (EscapedEvent);
    FreePool (EscapedMessage);
    return;
  }

  AsciiSPrint (
    Line,
    LineSize,
    "{\"tool_version\":\"%a\",\"sequence\":%u,\"event\":\"%a\",\"level\":\"%a\",\"message\":\"%a\"}\r\n",
    APP_VERSION,
    ++mLogSequence,
    EscapedEvent,
    Level,
    EscapedMessage
    );
  AsciiPrint ("%a", Line);
  if (mLogFile != NULL) {
    Size = AsciiStrLen (Line);
    ShellWriteFile (mLogFile, &Size, Line);
  }

  FreePool (Line);
  FreePool (EscapedEvent);
  FreePool (EscapedMessage);
}

STATIC
EFI_STATUS
WriteArtifact (
  IN CONST CHAR16  *Name,
  IN CONST VOID    *Data,
  IN UINTN         DataSize
  )
{
  SHELL_FILE_HANDLE  File;
  EFI_STATUS         Status;
  UINTN              Size;

  Status = ShellOpenFileByName (Name, &File, EFI_FILE_MODE_CREATE | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "artifact.open path=%s status=%r", Name, Status);
    return Status;
  }

  ShellSetFilePosition (File, 0);
  Size   = DataSize;
  Status = ShellWriteFile (File, &Size, (VOID *)Data);
  ShellCloseFile (&File);
  LogMessage (EFI_ERROR (Status) ? "ERROR" : "INFO", "artifact.write path=%s bytes=%u status=%r", Name, Size, Status);
  return Status;
}

STATIC
CHAR8 *
UnicodeToAsciiCopy (
  IN CONST CHAR16  *Value
  )
{
  CHAR8  *Result;
  UINTN  Index;
  UINTN  Length;

  if (Value == NULL) {
    return NULL;
  }

  Length = StrLen (Value);
  Result = AllocateZeroPool (Length + 1);
  if (Result == NULL) {
    return NULL;
  }

  for (Index = 0; Index < Length; Index++) {
    if (Value[Index] > 0x7F) {
      FreePool (Result);
      return NULL;
    }

    Result[Index] = (CHAR8)Value[Index];
  }

  return Result;
}

STATIC
CHAR16 *
AsciiToUnicodeCopy (
  IN CONST CHAR8  *Value
  )
{
  CHAR16  *Result;
  UINTN   Length;

  Length = AsciiStrLen (Value);
  Result = AllocateZeroPool ((Length + 1) * sizeof (*Result));
  if (Result != NULL) {
    AsciiStrToUnicodeStrS (Value, Result, Length + 1);
  }

  return Result;
}

STATIC
BOOLEAN
IsValidJsonValue (
  IN CONST CHAR8  *Value
  )
{
  if (Value == NULL) {
    return FALSE;
  }

  while (*Value != '\0') {
    if ((*Value < 0x20) || (*Value == '"') || (*Value == '\\')) {
      return FALSE;
    }

    Value++;
  }

  return TRUE;
}

STATIC
EFI_STATUS
ReplaceString (
  IN OUT CHAR8        **Destination,
  IN CONST CHAR8      *Value,
  IN UINTN            ValueLength,
  IN CONST CHAR8      *SettingId
  )
{
  CHAR8  *Replacement;

  if ((ValueLength == 0) || (ValueLength > MAX_SETTING_VALUE_SIZE)) {
    LogMessage ("ERROR", "bootstrap.setting.invalid id=%a size=%u", SettingId, ValueLength);
    return EFI_COMPROMISED_DATA;
  }

  Replacement = AllocateZeroPool (ValueLength + 1);
  if (Replacement == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  CopyMem (Replacement, Value, ValueLength);
  LogMessage ("INFO", "bootstrap.setting.applied id=%a old=%a new=%a", SettingId, *Destination, Replacement);
  if (*Destination != NULL) {
    FreePool (*Destination);
  }

  *Destination = Replacement;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ReplaceUnicodeString (
  IN OUT CHAR16       **Destination,
  IN CONST CHAR8      *Value
  )
{
  CHAR16  *Replacement;

  Replacement = AsciiToUnicodeCopy (Value);
  if (Replacement == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  if (*Destination != NULL) {
    FreePool (*Destination);
  }

  *Destination = Replacement;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ReplaceConfigString (
  IN OUT CHAR8        **Destination,
  IN CONST CHAR8      *Value
  )
{
  CHAR8  *Replacement;

  if ((Value == NULL) || (AsciiStrLen (Value) > MAX_SETTING_VALUE_SIZE)) {
    return EFI_INVALID_PARAMETER;
  }

  Replacement = AllocateCopyPool (AsciiStrSize (Value), Value);
  if (Replacement == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  if (*Destination != NULL) {
    FreePool (*Destination);
  }

  *Destination = Replacement;
  return EFI_SUCCESS;
}

STATIC
VOID
PrintUsage (
  VOID
  )
{
  AsciiPrint (
    "DfciRecoveryClient " APP_VERSION "\n"
    "Usage:\n"
    "  DfciRecoveryClient [--config FILE] --bootstrap-url URL --tenant-id ID --registration-id ID\n"
    "    --manufacturer TEXT --model TEXT --serial-number TEXT\n"
    "    --owner-cert-thumbprint HEX --https-thumbprint HEX\n"
    "    --tls-version TLSv1.2 --tls-ciphers LIST [options]\n\n"
    "Options:\n"
    "  --config FILE            Load key=value settings; CLI values override them\n"
    "  --recovery-url URL       Optional when supplied by bootstrap SettingsPacket\n"
    "  --https-ca-cert FILE     DER CA certificate used only for this run\n"
    "                           (config key: https_ca_cert)\n"
    "  --output-dir DIR         Artifact directory (default: DfciRecoveryClient)\n"
    "                           (config key: output_dir)\n"
    "  --timeout SECONDS        Per-operation timeout (default: 90)\n"
    "Cipher LIST accepts colon-separated OpenSSL or IANA names for the four\n"
    "ECDHE-RSA AES 128/256 GCM/CBC SHA256/SHA384 suites used by DFCI.\n"
    );
}

STATIC
BOOLEAN
CipherNameToId (
  IN CONST CHAR8  *Name,
  IN UINTN        Length,
  OUT UINT16      *CipherId
  )
{
  typedef struct { CONST CHAR8 *Name; UINT16 Id; } CIPHER_MAP;
  STATIC CONST CIPHER_MAP  Map[] = {
    { "ECDHE-RSA-AES256-GCM-SHA384",          TLS_ECDHE_RSA_AES_256_GCM },
    { "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384", TLS_ECDHE_RSA_AES_256_GCM },
    { "ECDHE-RSA-AES128-GCM-SHA256",          TLS_ECDHE_RSA_AES_128_GCM },
    { "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256", TLS_ECDHE_RSA_AES_128_GCM },
    { "ECDHE-RSA-AES256-SHA384",              TLS_ECDHE_RSA_AES_256_CBC },
    { "TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA384", TLS_ECDHE_RSA_AES_256_CBC },
    { "ECDHE-RSA-AES128-SHA256",              TLS_ECDHE_RSA_AES_128_CBC },
    { "TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256", TLS_ECDHE_RSA_AES_128_CBC }
  };
  UINTN  Index;

  for (Index = 0; Index < ARRAY_SIZE (Map); Index++) {
    if ((AsciiStrLen (Map[Index].Name) == Length) && (AsciiStrnCmp (Map[Index].Name, Name, Length) == 0)) {
      *CipherId = Map[Index].Id;
      return TRUE;
    }
  }

  return FALSE;
}

/**
  Parse a colon-separated list of cipher names into their corresponding IDs.

  @param[in]  Value        Colon-separated list of cipher names.
  @param[out] CipherIds    Array of cipher IDs.
  @param[out] CipherCount  Number of cipher IDs.

  @retval EFI_SUCCESS           Successfully parsed the cipher list.
  @retval EFI_INVALID_PARAMETER Value is NULL or empty.
  @retval EFI_OUT_OF_RESOURCES  Memory allocation failed.
  @retval EFI_UNSUPPORTED       One or more cipher names are not supported.
*/
STATIC
EFI_STATUS
ParseCipherList (
  IN CONST CHAR8    *Value,
  OUT UINT16        **CipherIds,
  OUT UINTN         *CipherCount
  )
{
  CHAR8   *Ascii;
  CHAR8   *Start;
  CHAR8   *Current;
  UINT16  *Ids;
  UINTN   Count;
  UINTN   Length;

  Ascii = AllocateCopyPool (AsciiStrSize (Value), Value);
  if (Ascii == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  //count colons to determine the number of ciphers
  Count = 1;
  for (Current = Ascii; *Current != '\0'; Current++) {
    if (*Current == ':') {
      Count++;
    }
  }

  //allocate memory for the cipher IDs
  Ids = AllocateZeroPool (Count * sizeof (*Ids));
  if (Ids == NULL) {
    FreePool (Ascii);
    return EFI_OUT_OF_RESOURCES;
  }

  //parse the cipher list into IDs
  Count = 0;
  Start = Ascii;
  for (Current = Ascii; ; Current++) {
    if ((*Current == ':') || (*Current == '\0')) {
      Length = (UINTN)(Current - Start);
      if ((Length == 0) || !CipherNameToId (Start, Length, &Ids[Count])) {
        LogMessage ("ERROR", "tls.cipher.unsupported value=%.*a", Length, Start);
        FreePool (Ids);
        FreePool (Ascii);
        return EFI_UNSUPPORTED;
      }

      LogMessage ("INFO", "tls.cipher.configured name=%.*a id=0x%04x", Length, Start, Ids[Count]);
      Count++;
      if (*Current == '\0') {
        break;
      }

      Start = Current + 1;
    }
  }

  FreePool (Ascii);
  *CipherIds   = Ids;
  *CipherCount = Count;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
AssignConfigValue (
  IN OUT CLIENT_CONFIG  *Config,
  IN CONST CHAR8        *Key,
  IN CONST CHAR8        *Value
  )
{
  UINTN       Seconds;
  EFI_STATUS  Status;

  if (AsciiStrCmp (Key, "bootstrap_url") == 0) {
    return ReplaceConfigString (&Config->BootstrapUrl, Value);
  } else if (AsciiStrCmp (Key, "recovery_url") == 0) {
    return ReplaceConfigString (&Config->RecoveryUrl, Value);
  } else if (AsciiStrCmp (Key, "tenant_id") == 0) {
    return ReplaceConfigString (&Config->TenantId, Value);
  } else if (AsciiStrCmp (Key, "registration_id") == 0) {
    return ReplaceConfigString (&Config->RegistrationId, Value);
  } else if (AsciiStrCmp (Key, "manufacturer") == 0) {
    return ReplaceConfigString (&Config->Manufacturer, Value);
  } else if (AsciiStrCmp (Key, "model") == 0) {
    return ReplaceConfigString (&Config->Model, Value);
  } else if (AsciiStrCmp (Key, "serial_number") == 0) {
    return ReplaceConfigString (&Config->SerialNumber, Value);
  } else if (AsciiStrCmp (Key, "owner_cert_thumbprint") == 0) {
    return ReplaceConfigString (&Config->OwnerThumbprint, Value);
  } else if (AsciiStrCmp (Key, "https_thumbprint") == 0) {
    return ReplaceConfigString (&Config->HttpsThumbprint, Value);
  } else if (AsciiStrCmp (Key, "https_ca_cert") == 0) {
    return ReplaceUnicodeString (&Config->HttpsCaCert, Value);
  } else if (AsciiStrCmp (Key, "output_dir") == 0) {
    return ReplaceUnicodeString (&Config->OutputDir, Value);
  } else if (AsciiStrCmp (Key, "tls_version") == 0) {
    return ReplaceConfigString (&Config->TlsVersion, Value);
  } else if (AsciiStrCmp (Key, "tls_ciphers") == 0) {
    return ReplaceConfigString (&Config->TlsCiphers, Value);
  } else if (AsciiStrCmp (Key, "timeout") == 0) {
    Status = AsciiStrDecimalToUintnS (Value, NULL, &Seconds);
    if (EFI_ERROR (Status) || (Seconds == 0) || (Seconds > 3600)) {
      return EFI_INVALID_PARAMETER;
    }

    Config->TimeoutMs = (UINT32)(Seconds * 1000);
    return EFI_SUCCESS;
  }

  return EFI_NOT_FOUND;
}

STATIC
CHAR8 *
TrimAscii (
  IN OUT CHAR8  *Value
  )
{
  CHAR8  *End;

  while ((*Value == ' ') || (*Value == '\t')) {
    Value++;
  }

  End = Value + AsciiStrLen (Value);
  while ((End > Value) && ((End[-1] == ' ') || (End[-1] == '\t'))) {
    End--;
  }

  *End = '\0';
  return Value;
}

STATIC
EFI_STATUS
LoadConfigFile (
  IN CONST CHAR16      *Path,
  IN OUT CLIENT_CONFIG *Config
  )
{
  SHELL_FILE_HANDLE  File;
  UINT64             FileSize;
  CHAR8              *Buffer;
  CHAR8              *Line;
  CHAR8              *Next;
  CHAR8              *Equals;
  CHAR8              *Key;
  CHAR8              *Value;
  UINTN              ReadSize;
  UINTN              LineNumber;
  UINTN              Length;
  CHAR8              LineEnding;
  EFI_STATUS         Status;

  Status = ShellOpenFileByName (Path, &File, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    AsciiPrint ("Unable to open config file %s: %r\n", Path, Status);
    return Status;
  }

  Status = ShellGetFileSize (File, &FileSize);
  if (EFI_ERROR (Status) || (FileSize == 0) || (FileSize > MAX_SETTING_VALUE_SIZE)) {
    ShellCloseFile (&File);
    return EFI_BAD_BUFFER_SIZE;
  }

  Buffer = AllocateZeroPool ((UINTN)FileSize + 1);
  if (Buffer == NULL) {
    ShellCloseFile (&File);
    return EFI_OUT_OF_RESOURCES;
  }

  ReadSize = (UINTN)FileSize;
  Status   = ShellReadFile (File, &ReadSize, Buffer);
  ShellCloseFile (&File);
  if (EFI_ERROR (Status) || (ReadSize != FileSize)) {
    FreePool (Buffer);
    return EFI_DEVICE_ERROR;
  }

  Line       = Buffer;
  LineNumber = 0;
  if ((ReadSize >= 3) && ((UINT8)Line[0] == 0xEF) && ((UINT8)Line[1] == 0xBB) && ((UINT8)Line[2] == 0xBF)) {
    Line += 3;
  }

  while (*Line != '\0') {
    LineNumber++;
    Next = Line;
    while ((*Next != '\0') && (*Next != '\r') && (*Next != '\n')) {
      Next++;
    }

    if (*Next != '\0') {
      LineEnding = *Next;
      *Next++ = '\0';
      if (((LineEnding == '\r') && (*Next == '\n')) || ((LineEnding == '\n') && (*Next == '\r'))) {
        Next++;
      }
    }

    Key = TrimAscii (Line);
    if ((*Key != '\0') && (*Key != '#')) {
      Equals = AsciiStrStr (Key, "=");
      if (Equals == NULL) {
        Status = EFI_INVALID_PARAMETER;
        goto InvalidLine;
      }

      *Equals = '\0';
      Value   = TrimAscii (Equals + 1);
      Key     = TrimAscii (Key);
      Length  = AsciiStrLen (Value);
      if ((Length >= 2) && (Value[0] == '"') && (Value[Length - 1] == '"')) {
        Value[Length - 1] = '\0';
        Value++;
      } else if ((Length > 0) && ((Value[0] == '"') || (Value[Length - 1] == '"'))) {
        Status = EFI_INVALID_PARAMETER;
        goto InvalidLine;
      }

      Status = AssignConfigValue (Config, Key, Value);
      if (EFI_ERROR (Status)) {
InvalidLine:
        AsciiPrint ("Invalid config entry at %s:%u (key '%a'): %r\n", Path, LineNumber, Key, Status);
        FreePool (Buffer);
        return Status;
      }
    }

    Line = Next;
  }

  FreePool (Buffer);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ParseCommandLine (
  OUT CLIENT_CONFIG  *Config
  )
{
  LIST_ENTRY    *Package;
  CHAR16        *Problem;
  CONST CHAR16  *Value;
  CHAR8         *AsciiValue;
  EFI_STATUS    Status;
  UINTN         Seconds;

  ZeroMem (Config, sizeof (*Config));
  Config->TimeoutMs = HTTP_TIMEOUT_MS;
  Problem           = NULL;
  Status            = ShellCommandLineParseEx (mParamList, &Package, &Problem, FALSE, TRUE);
  if (EFI_ERROR (Status)) {
    AsciiPrint ("Invalid parameter %s (%r)\n", Problem, Status);
    if (Problem != NULL) {
      FreePool (Problem);
    }

    return Status;
  }

  if (ShellCommandLineGetFlag (Package, L"--help") || ShellCommandLineGetFlag (Package, L"-?")) {
    PrintUsage ();
    ShellCommandLineFreeVarList (Package);
    return EFI_ABORTED;
  }

  Value = ShellCommandLineGetValue (Package, L"--config");
  if (Value != NULL) {
    Status = LoadConfigFile (Value, Config);
    if (EFI_ERROR (Status)) {
      goto Done;
    }
  }

  #define GET_ASCII(Name, Field)                                          \
    do {                                                                  \
      Value = ShellCommandLineGetValue (Package, Name);                   \
      if (Value != NULL) {                                                \
        AsciiValue = UnicodeToAsciiCopy (Value);                          \
        if (AsciiValue == NULL) {                                         \
          Status = EFI_INVALID_PARAMETER;                                 \
          goto Done;                                                      \
        }                                                                 \
        if (Config->Field != NULL) {                                      \
          FreePool (Config->Field);                                       \
        }                                                                 \
        Config->Field = AsciiValue;                                       \
      }                                                                   \
    } while (FALSE)

  GET_ASCII (L"--bootstrap-url", BootstrapUrl);
  GET_ASCII (L"--recovery-url", RecoveryUrl);
  GET_ASCII (L"--tenant-id", TenantId);
  GET_ASCII (L"--registration-id", RegistrationId);
  GET_ASCII (L"--manufacturer", Manufacturer);
  GET_ASCII (L"--model", Model);
  GET_ASCII (L"--serial-number", SerialNumber);
  GET_ASCII (L"--owner-cert-thumbprint", OwnerThumbprint);
  GET_ASCII (L"--https-thumbprint", HttpsThumbprint);
  GET_ASCII (L"--tls-version", TlsVersion);
  GET_ASCII (L"--tls-ciphers", TlsCiphers);

  Value = ShellCommandLineGetValue (Package, L"--https-ca-cert");
  if (Value != NULL) {
    if (Config->HttpsCaCert != NULL) {
      FreePool (Config->HttpsCaCert);
    }

    Config->HttpsCaCert = AllocateCopyPool (StrSize (Value), Value);
  }

  Value = ShellCommandLineGetValue (Package, L"--output-dir");
  if (Value != NULL) {
    if (Config->OutputDir != NULL) {
      FreePool (Config->OutputDir);
    }

    Config->OutputDir = AllocateCopyPool (StrSize (Value), Value);
  } else if (Config->OutputDir == NULL) {
    Config->OutputDir = AllocateCopyPool (sizeof (L"DfciRecoveryClient"), L"DfciRecoveryClient");
  }

  Value = ShellCommandLineGetValue (Package, L"--timeout");
  if (Value != NULL) {
    Status = StrDecimalToUintnS (Value, NULL, &Seconds);
    if (EFI_ERROR (Status) || (Seconds == 0) || (Seconds > 3600)) {
      Status = EFI_INVALID_PARAMETER;
      goto Done;
    }

    Config->TimeoutMs = (UINT32)(Seconds * 1000);
  }

  if ((Config->TlsVersion == NULL) || (AsciiStrCmp (Config->TlsVersion, "TLSv1.2") != 0)) {
    AsciiPrint ("--tls-version must be TLSv1.2; HttpDxe does not expose reliable per-request version selection\n");
    Status = EFI_UNSUPPORTED;
    goto Done;
  }

  if (Config->TlsCiphers == NULL) {
    Status = EFI_INVALID_PARAMETER;
    goto Done;
  }

  Status = ParseCipherList (Config->TlsCiphers, &Config->CipherIds, &Config->CipherCount);
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  if ((Config->BootstrapUrl == NULL) || (Config->TenantId == NULL) ||
      (Config->RegistrationId == NULL) || (Config->Manufacturer == NULL) ||
      (Config->Model == NULL) || (Config->SerialNumber == NULL) ||
      (Config->OwnerThumbprint == NULL) || (Config->HttpsThumbprint == NULL) ||
      (Config->OutputDir == NULL))
  {
    AsciiPrint ("Missing required parameter. Use --help for the complete command.\n");
    Status = EFI_INVALID_PARAMETER;
    goto Done;
  }

  if (!IsValidJsonValue (Config->TenantId) || !IsValidJsonValue (Config->RegistrationId) ||
      !IsValidJsonValue (Config->Manufacturer) || !IsValidJsonValue (Config->Model) ||
      !IsValidJsonValue (Config->SerialNumber) || !IsValidJsonValue (Config->OwnerThumbprint) ||
      !IsValidJsonValue (Config->HttpsThumbprint))
  {
    AsciiPrint ("Request values must be printable ASCII without quotes or backslashes.\n");
    Status = EFI_INVALID_PARAMETER;
  }

Done:
  ShellCommandLineFreeVarList (Package);
  return Status;
}

STATIC
EFI_STATUS
SaveVariable (
  IN CONST CHAR16       *Name,
  IN CONST EFI_GUID     *Guid,
  OUT SAVED_VARIABLE    *Saved
  )
{
  EFI_STATUS  Status;

  ZeroMem (Saved, sizeof (*Saved));
  Status = gRT->GetVariable ((CHAR16 *)Name, (EFI_GUID *)Guid, &Saved->Attributes, &Saved->Size, NULL);
  if (Status == EFI_NOT_FOUND) {
    Saved->Captured = TRUE;
    return EFI_SUCCESS;
  }

  if (Status != EFI_BUFFER_TOO_SMALL) {
    return Status;
  }

  Saved->Data = AllocatePool (Saved->Size);
  if (Saved->Data == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gRT->GetVariable ((CHAR16 *)Name, (EFI_GUID *)Guid, &Saved->Attributes, &Saved->Size, Saved->Data);
  Saved->Captured = !EFI_ERROR (Status);
  Saved->Present = !EFI_ERROR (Status);
  return Status;
}

STATIC
VOID
RestoreVariable (
  IN CONST CHAR16       *Name,
  IN CONST EFI_GUID     *Guid,
  IN OUT SAVED_VARIABLE *Saved
  )
{
  EFI_STATUS  Status;

  if (!Saved->Captured) {
    return;
  }

  Status = gRT->SetVariable (
                  (CHAR16 *)Name,
                  (EFI_GUID *)Guid,
                  Saved->Present ? Saved->Attributes : 0,
                  Saved->Present ? Saved->Size : 0,
                  Saved->Present ? Saved->Data : NULL
                  );
  LogMessage (EFI_ERROR (Status) ? "ERROR" : "INFO", "tls.variable.restore name=%s status=%r", Name, Status);
  if (Saved->Data != NULL) {
    FreePool (Saved->Data);
  }
}

STATIC
EFI_STATUS
ReadFile (
  IN CONST CHAR16  *Path,
  OUT VOID         **Data,
  OUT UINTN        *DataSize
  )
{
  SHELL_FILE_HANDLE  File;
  EFI_STATUS         Status;
  UINT64             FileSize;

  Status = ShellOpenFileByName (Path, &File, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ShellGetFileSize (File, &FileSize);
  if (EFI_ERROR (Status) || (FileSize == 0) || (FileSize > MAX_SETTING_VALUE_SIZE)) {
    ShellCloseFile (&File);
    return EFI_BAD_BUFFER_SIZE;
  }

  *Data = AllocatePool ((UINTN)FileSize);
  if (*Data == NULL) {
    ShellCloseFile (&File);
    return EFI_OUT_OF_RESOURCES;
  }

  *DataSize = (UINTN)FileSize;
  Status    = ShellReadFile (File, DataSize, *Data);
  ShellCloseFile (&File);
  return Status;
}

STATIC
EFI_STATUS
SetTlsCaCertificate (
  IN CONST VOID  *Certificate,
  IN UINTN       CertificateSize
  )
{
  EFI_SIGNATURE_LIST  *List;
  EFI_SIGNATURE_DATA  *Signature;
  UINTN               ListSize;
  EFI_STATUS          Status;

  if ((Certificate == NULL) || (CertificateSize == 0) || (CertificateSize > MAX_SETTING_VALUE_SIZE)) {
    return EFI_INVALID_PARAMETER;
  }

  ListSize = sizeof (*List) + sizeof (*Signature) - 1 + CertificateSize;
  List     = AllocateZeroPool (ListSize);
  if (List == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  CopyGuid (&List->SignatureType, &gEfiCertX509Guid);
  List->SignatureListSize = (UINT32)ListSize;
  List->SignatureSize     = (UINT32)(sizeof (*Signature) - 1 + CertificateSize);
  Signature               = (EFI_SIGNATURE_DATA *)(List + 1);
  CopyGuid (&Signature->SignatureOwner, &gEfiCallerIdGuid);
  CopyMem (Signature->SignatureData, Certificate, CertificateSize);
  //
  // Delete first so an existing variable with different attributes cannot
  // block the replacement.
  //
  gRT->SetVariable (EFI_TLS_CA_CERTIFICATE_VARIABLE, &gEfiTlsCaCertificateGuid, 0, 0, NULL);
  Status = gRT->SetVariable (
                  EFI_TLS_CA_CERTIFICATE_VARIABLE,
                  &gEfiTlsCaCertificateGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS,
                  ListSize,
                  List
                  );
  FreePool (List);
  return Status;
}

STATIC
EFI_STATUS
InstallTlsConfiguration (
  IN CLIENT_CONFIG  *Config,
  OUT SAVED_VARIABLE *SavedCiphers,
  OUT SAVED_VARIABLE *SavedCa
  )
{
  VOID                *Certificate;
  UINTN               CertificateSize;
  UINT8               *WireCiphers;
  UINTN               Index;
  EFI_STATUS          Status;

  Status = SaveVariable (EDKII_HTTP_TLS_CIPHER_LIST_VARIABLE, &gEdkiiHttpTlsCipherListGuid, SavedCiphers);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  WireCiphers = AllocatePool (Config->CipherCount * sizeof (UINT16));
  if (WireCiphers == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  for (Index = 0; Index < Config->CipherCount; Index++) {
    WireCiphers[Index * 2]     = (UINT8)(Config->CipherIds[Index] >> 8);
    WireCiphers[Index * 2 + 1] = (UINT8)Config->CipherIds[Index];
  }

  Status = gRT->SetVariable (
                  EDKII_HTTP_TLS_CIPHER_LIST_VARIABLE,
                  &gEdkiiHttpTlsCipherListGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS,
                  Config->CipherCount * sizeof (UINT16),
                  WireCiphers
                  );
  FreePool (WireCiphers);
  LogMessage (EFI_ERROR (Status) ? "ERROR" : "INFO", "tls.cipher.variable count=%u status=%r", Config->CipherCount, Status);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Always capture the original CA variable: bootstrap may replace it even
  // when no input certificate was supplied.
  //
  Status = SaveVariable (EFI_TLS_CA_CERTIFICATE_VARIABLE, &gEfiTlsCaCertificateGuid, SavedCa);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Config->HttpsCaCert == NULL) {
    LogMessage ("INFO", "tls.ca.input absent; bootstrap must supply %a before recovery", HTTPS_CERT_ID);
    return EFI_SUCCESS;
  }

  Status = ReadFile (Config->HttpsCaCert, &Certificate, &CertificateSize);
  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "tls.ca.read path=%s status=%r", Config->HttpsCaCert, Status);
    return Status;
  }

  Status = SetTlsCaCertificate (Certificate, CertificateSize);
  LogMessage (EFI_ERROR (Status) ? "ERROR" : "INFO", "tls.ca.install source=input path=%s bytes=%u status=%r", Config->HttpsCaCert, CertificateSize, Status);
  if (EFI_ERROR (Status)) {
    FreePool (Certificate);
    return Status;
  }

  Config->HttpsCaCertData     = Certificate;
  Config->HttpsCaCertDataSize = CertificateSize;
  Config->HttpsCaCertSource   = "input";
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
InstallRecoveryCaCertificate (
  IN CLIENT_CONFIG  *Config
  )
{
  EFI_STATUS  Status;

  if (Config->HttpsCaCertData == NULL) {
    LogMessage ("ERROR", "recovery.tls.ca.missing provide --https-ca-cert/https_ca_cert or bootstrap %a", HTTPS_CERT_ID);
    return EFI_NOT_FOUND;
  }

  Status = SetTlsCaCertificate (Config->HttpsCaCertData, Config->HttpsCaCertDataSize);
  LogMessage (
    EFI_ERROR (Status) ? "ERROR" : "INFO",
    "recovery.tls.ca.install source=%a bytes=%u status=%r",
    Config->HttpsCaCertSource,
    Config->HttpsCaCertDataSize,
    Status
    );
  return Status;
}

STATIC
EFI_STATUS
GetIpv4StationAddress (
  IN EFI_IP4_CONFIG2_PROTOCOL  *Ip4Config2,
  OUT EFI_IPv4_ADDRESS         *StationAddress
  )
{
  EFI_IP4_CONFIG2_INTERFACE_INFO  *Info;
  UINTN                           DataSize;
  EFI_STATUS                      Status;

  DataSize = 0;
  Info     = NULL;
  Status   = Ip4Config2->GetData (
                           Ip4Config2,
                           Ip4Config2DataTypeInterfaceInfo,
                           &DataSize,
                           NULL
                           );
  if (Status != EFI_BUFFER_TOO_SMALL) {
    return Status;
  }

  Info = AllocatePool (DataSize);
  if (Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = Ip4Config2->GetData (
                         Ip4Config2,
                         Ip4Config2DataTypeInterfaceInfo,
                         &DataSize,
                         Info
                         );
  if (!EFI_ERROR (Status)) {
    CopyMem (StationAddress, &Info->StationAddress, sizeof (*StationAddress));
  }

  FreePool (Info);
  return Status;
}

STATIC
EFI_STATUS
WaitForIpv4Mapping (
  IN EFI_HANDLE  NicHandle,
  IN UINT32      TimeoutMs
  )
{
  EFI_IP4_CONFIG2_PROTOCOL  *Ip4Config2;
  EFI_IP4_CONFIG2_POLICY    Policy;
  EFI_IPv4_ADDRESS          StationAddress;
  EFI_STATUS                Status;
  UINT32                    ElapsedMs;

  Status = gBS->HandleProtocol (NicHandle, &gEfiIp4Config2ProtocolGuid, (VOID **)&Ip4Config2);
  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "network.ipv4.protocol status=%r", Status);
    return Status;
  }

  ZeroMem (&StationAddress, sizeof (StationAddress));
  Status = GetIpv4StationAddress (Ip4Config2, &StationAddress);
  if (!EFI_ERROR (Status) && !IsZeroBuffer (&StationAddress, sizeof (StationAddress))) {
    LogMessage ("INFO", "network.ipv4.ready address=%u.%u.%u.%u", StationAddress.Addr[0], StationAddress.Addr[1], StationAddress.Addr[2], StationAddress.Addr[3]);
    return EFI_SUCCESS;
  }

  Policy = Ip4Config2PolicyDhcp;
  Status = Ip4Config2->SetData (
                         Ip4Config2,
                         Ip4Config2DataTypePolicy,
                         sizeof (Policy),
                         &Policy
                         );
  LogMessage ((EFI_ERROR (Status) && (Status != EFI_ABORTED)) ? "ERROR" : "INFO", "network.dhcp.start status=%r", Status);
  if (EFI_ERROR (Status) && (Status != EFI_ABORTED)) {
    return Status;
  }

  for (ElapsedMs = 0; ElapsedMs < TimeoutMs; ElapsedMs += 250) {
    gBS->Stall (250 * 1000);
    ZeroMem (&StationAddress, sizeof (StationAddress));
    Status = GetIpv4StationAddress (Ip4Config2, &StationAddress);
    if (!EFI_ERROR (Status) && !IsZeroBuffer (&StationAddress, sizeof (StationAddress))) {
      LogMessage ("INFO", "network.dhcp.complete elapsed_ms=%u address=%u.%u.%u.%u", ElapsedMs + 250, StationAddress.Addr[0], StationAddress.Addr[1], StationAddress.Addr[2], StationAddress.Addr[3]);
      return EFI_SUCCESS;
    }
  }

  LogMessage ("ERROR", "network.dhcp.timeout timeout_ms=%u last_status=%r", TimeoutMs, Status);
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
WaitForToken (
  IN EFI_HTTP_PROTOCOL  *Http,
  IN EFI_EVENT          Event,
  IN UINT32             TimeoutMs
  )
{
  EFI_EVENT   Timer;
  EFI_STATUS  Status;

  Status = gBS->CreateEvent (EVT_TIMER, 0, NULL, NULL, &Timer);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->SetTimer (Timer, TimerRelative, (UINT64)TimeoutMs * 10000);
  while (!EFI_ERROR (Status)) {
    Http->Poll (Http);
    if (gBS->CheckEvent (Event) == EFI_SUCCESS) {
      Status = EFI_SUCCESS;
      break;
    }

    if (gBS->CheckEvent (Timer) == EFI_SUCCESS) {
      Status = EFI_TIMEOUT;
      break;
    }
  }

  gBS->CloseEvent (Timer);
  return Status;
}

STATIC
EFI_STATUS
CreateHttpSession (
  IN EFI_HANDLE     NicHandle,
  IN UINT32         TimeoutMs,
  OUT HTTP_SESSION  *Session
  )
{
  EFI_STATUS  Status;

  ZeroMem (Session, sizeof (*Session));
  Status = gBS->HandleProtocol (NicHandle, &gEfiHttpServiceBindingProtocolGuid, (VOID **)&Session->ServiceBinding);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Session->ServiceBinding->CreateChild (Session->ServiceBinding, &Session->ChildHandle);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->HandleProtocol (Session->ChildHandle, &gEfiHttpProtocolGuid, (VOID **)&Session->Http);
  if (EFI_ERROR (Status)) {
    Session->ServiceBinding->DestroyChild (Session->ServiceBinding, Session->ChildHandle);
    Session->ChildHandle = NULL;
    return Status;
  }

  Session->IPv4Node.UseDefaultAddress        = TRUE;
  Session->HttpConfig.HttpVersion            = HttpVersion11;
  Session->HttpConfig.TimeOutMillisec        = TimeoutMs;
  Session->HttpConfig.LocalAddressIsIPv6     = FALSE;
  Session->HttpConfig.AccessPoint.IPv4Node   = &Session->IPv4Node;
  Status = Session->Http->Configure (Session->Http, &Session->HttpConfig);
  LogMessage (EFI_ERROR (Status) ? "ERROR" : "INFO", "http.configure timeout_ms=%u status=%r", TimeoutMs, Status);
  if (EFI_ERROR (Status)) {
    Session->ServiceBinding->DestroyChild (Session->ServiceBinding, Session->ChildHandle);
    Session->ChildHandle = NULL;
    Session->Http        = NULL;
  }

  return Status;
}

STATIC
VOID
DestroyHttpSession (
  IN OUT HTTP_SESSION  *Session
  )
{
  if (Session->Http != NULL) {
    Session->Http->Configure (Session->Http, NULL);
  }

  if ((Session->ServiceBinding != NULL) && (Session->ChildHandle != NULL)) {
    Session->ServiceBinding->DestroyChild (Session->ServiceBinding, Session->ChildHandle);
  }

  ZeroMem (Session, sizeof (*Session));
}

STATIC
EFI_STATUS
BuildHeaders (
  IN CONST CHAR8       *Url,
  IN UINTN             BodySize,
  OUT EFI_HTTP_HEADER  **Headers,
  OUT UINTN            *HeaderCount
  )
{
  VOID        *Parser;
  EFI_STATUS  Status;
  CHAR8       Length[32];

  *HeaderCount = (BodySize == 0) ? 4 : 5;
  *Headers     = AllocateZeroPool (*HeaderCount * sizeof (**Headers));
  if (*Headers == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = HttpParseUrl ((CHAR8 *)Url, (UINT32)AsciiStrLen (Url), FALSE, &Parser);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  (*Headers)[0].FieldName = AllocateCopyPool (sizeof (HTTP_HEADER_HOST), HTTP_HEADER_HOST);
  if ((*Headers)[0].FieldName == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = HttpUrlGetHostName ((CHAR8 *)Url, Parser, &(*Headers)[0].FieldValue);
  HttpUrlFreeParser (Parser);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = HttpSetFieldNameAndValue (&(*Headers)[1], HTTP_HEADER_USER_AGENT, "DFCI-Agent");
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = HttpSetFieldNameAndValue (&(*Headers)[2], HTTP_HEADER_ACCEPT, "*/*");
  if (EFI_ERROR (Status)) {
    return Status;
  }

  AsciiSPrint (Length, sizeof (Length), "%u", BodySize);
  Status = HttpSetFieldNameAndValue (&(*Headers)[3], HTTP_HEADER_CONTENT_LENGTH, Length);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (BodySize != 0) {
    Status = HttpSetFieldNameAndValue (&(*Headers)[4], HTTP_HEADER_CONTENT_TYPE, "application/json");
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  return EFI_SUCCESS;
}

STATIC
VOID
LogHttpHeaders (
  IN UINTN            RequestId,
  IN CONST CHAR8      *Direction,
  IN UINTN            HeaderCount,
  IN EFI_HTTP_HEADER  *Headers
  )
{
  UINTN  Index;

  for (Index = 0; Index < HeaderCount; Index++) {
    LogMessage (
      "INFO",
      "http.%a.header request_id=%u index=%u name=%a value=%a",
      Direction,
      RequestId,
      Index,
      (Headers[Index].FieldName == NULL) ? "" : Headers[Index].FieldName,
      (Headers[Index].FieldValue == NULL) ? "" : Headers[Index].FieldValue
      );
  }
}

STATIC
EFI_STATUS
HttpTransaction (
  IN HTTP_SESSION       *Session,
  IN CONST CHAR8        *Phase,
  IN CONST CHAR8        *Operation,
  IN UINTN              Attempt,
  IN EFI_HTTP_METHOD    Method,
  IN CONST CHAR8        *Url,
  IN CONST VOID         *Body OPTIONAL,
  IN UINTN              BodySize,
  IN UINT32             TimeoutMs,
  OUT HTTP_RESPONSE     *Result
  )
{
  EFI_HTTP_REQUEST_DATA   RequestData;
  EFI_HTTP_RESPONSE_DATA  ResponseData;
  EFI_HTTP_MESSAGE        RequestMessage;
  EFI_HTTP_MESSAGE        ResponseMessage;
  EFI_HTTP_TOKEN          RequestToken;
  EFI_HTTP_TOKEN          ResponseToken;
  EFI_HTTP_HEADER         *LengthHeader;
  EFI_HTTP_HEADER         *LocationHeader;
  EFI_HTTP_HEADER         *RetryAfterHeader;
  EFI_STATUS              Status;
  CONST CHAR8             *FailureStage;
  CONST CHAR8             *MethodName;
  CHAR16                  *UnicodeUrl;
  UINTN                   ContentLength;
  UINTN                   Current;
  UINTN                   RequestId;

  ZeroMem (Result, sizeof (*Result));
  RequestId = ++mHttpRequestSequence;
  MethodName = (Method == HttpMethodPost) ? "POST" : "GET";
  UnicodeUrl = AllocateZeroPool ((AsciiStrLen (Url) + 1) * sizeof (CHAR16));
  if (UnicodeUrl == NULL) {
    LogMessage ("ERROR", "http.request.failed request_id=%u phase=%a operation=%a attempt=%u stage=url_allocate method=%a url=%a status=%r", RequestId, Phase, Operation, Attempt, MethodName, Url, EFI_OUT_OF_RESOURCES);
    return EFI_OUT_OF_RESOURCES;
  }

  AsciiStrToUnicodeStrS (Url, UnicodeUrl, AsciiStrLen (Url) + 1);
  ZeroMem (&RequestData, sizeof (RequestData));
  RequestData.Method = Method;
  RequestData.Url    = UnicodeUrl;
  ZeroMem (&RequestMessage, sizeof (RequestMessage));
  RequestMessage.Data.Request = &RequestData;
  RequestMessage.Body         = (VOID *)Body;
  RequestMessage.BodyLength   = BodySize;
  Status = BuildHeaders (Url, BodySize, &RequestMessage.Headers, &RequestMessage.HeaderCount);
  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "http.request.failed request_id=%u phase=%a operation=%a attempt=%u stage=build_headers method=%a url=%a status=%r", RequestId, Phase, Operation, Attempt, MethodName, Url, Status);
    goto Done;
  }

  LogMessage ("INFO", "http.request.start request_id=%u phase=%a operation=%a attempt=%u method=%a url=%a header_count=%u body_bytes=%u timeout_ms=%u", RequestId, Phase, Operation, Attempt, MethodName, Url, RequestMessage.HeaderCount, BodySize, TimeoutMs);
  LogHttpHeaders (RequestId, "request", RequestMessage.HeaderCount, RequestMessage.Headers);
  ZeroMem (&RequestToken, sizeof (RequestToken));
  RequestToken.Message = &RequestMessage;
  Status = gBS->CreateEvent (0, 0, NULL, NULL, &RequestToken.Event);
  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "http.request.failed request_id=%u phase=%a operation=%a attempt=%u stage=create_event method=%a url=%a status=%r", RequestId, Phase, Operation, Attempt, MethodName, Url, Status);
    goto Done;
  }

  RequestToken.Status = EFI_NOT_READY;
  FailureStage = "submit";
  Status = Session->Http->Request (Session->Http, &RequestToken);
  if (!EFI_ERROR (Status)) {
    FailureStage = "wait";
    Status = WaitForToken (Session->Http, RequestToken.Event, TimeoutMs);
  }

  if (!EFI_ERROR (Status)) {
    FailureStage = "completion";
    Status = RequestToken.Status;
  }

  if (EFI_ERROR (Status)) {
    Session->Http->Cancel (Session->Http, &RequestToken);
    LogMessage ("ERROR", "http.request.failed request_id=%u phase=%a operation=%a attempt=%u stage=%a method=%a url=%a status=%r token_status=%r hint=%a", RequestId, Phase, Operation, Attempt, FailureStage, MethodName, Url, Status, RequestToken.Status,
      Status == EFI_NO_MAPPING ? "IPv4 address/default route unavailable" :
      Status == EFI_SECURITY_VIOLATION ? "certificate/hostname validation" :
      (AsciiStrnCmp (Url, "https:", 6) == 0) ? "transport/DNS/TLS negotiation" : "transport/DNS/connection");
    gBS->CloseEvent (RequestToken.Event);
    goto Done;
  }

  gBS->CloseEvent (RequestToken.Event);
  LogMessage ("INFO", "http.request.complete request_id=%u phase=%a operation=%a attempt=%u method=%a url=%a body_bytes=%u", RequestId, Phase, Operation, Attempt, MethodName, Url, BodySize);
  ZeroMem (&ResponseData, sizeof (ResponseData));
  ResponseData.StatusCode = HTTP_STATUS_UNSUPPORTED_STATUS;
  ZeroMem (&ResponseMessage, sizeof (ResponseMessage));
  ResponseMessage.Data.Response = &ResponseData;
  ZeroMem (&ResponseToken, sizeof (ResponseToken));
  ResponseToken.Message = &ResponseMessage;
  Status = gBS->CreateEvent (0, 0, NULL, NULL, &ResponseToken.Event);
  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "http.response.failed request_id=%u phase=%a operation=%a attempt=%u stage=create_event method=%a url=%a status=%r", RequestId, Phase, Operation, Attempt, MethodName, Url, Status);
    goto Done;
  }

  ResponseToken.Status = EFI_NOT_READY;
  LogMessage ("INFO", "http.response.wait request_id=%u phase=%a operation=%a attempt=%u method=%a url=%a", RequestId, Phase, Operation, Attempt, MethodName, Url);
  FailureStage = "submit";
  Status = Session->Http->Response (Session->Http, &ResponseToken);
  if (!EFI_ERROR (Status)) {
    FailureStage = "wait";
    Status = WaitForToken (Session->Http, ResponseToken.Event, TimeoutMs);
  }

  if (!EFI_ERROR (Status)) {
    FailureStage = "completion";
    Status = ResponseToken.Status;
    if ((Status == EFI_HTTP_ERROR) && (ResponseData.StatusCode != HTTP_STATUS_UNSUPPORTED_STATUS)) {
      Status = EFI_SUCCESS;
    }
  }

  if (EFI_ERROR (Status)) {
    Session->Http->Cancel (Session->Http, &ResponseToken);
    LogMessage ("ERROR", "http.response.failed request_id=%u phase=%a operation=%a attempt=%u stage=%a method=%a url=%a status=%r token_status=%r hint=%a", RequestId, Phase, Operation, Attempt, FailureStage, MethodName, Url, Status, ResponseToken.Status,
      Status == EFI_SECURITY_VIOLATION ? "certificate/hostname validation" : "transport/server closed connection");
    gBS->CloseEvent (ResponseToken.Event);
    goto Done;
  }

  gBS->CloseEvent (ResponseToken.Event);
  Result->StatusCode = ResponseData.StatusCode;
  Result->Headers    = ResponseMessage.Headers;
  Result->HeaderCount = ResponseMessage.HeaderCount;
  LengthHeader = HttpFindHeader (Result->HeaderCount, Result->Headers, HTTP_HEADER_CONTENT_LENGTH);
  ContentLength = (LengthHeader == NULL) ? 0 : AsciiStrDecimalToUintn (LengthHeader->FieldValue);
  LogMessage ("INFO", "http.response.headers request_id=%u phase=%a operation=%a attempt=%u method=%a url=%a status=%u header_count=%u content_length=%u", RequestId, Phase, Operation, Attempt, MethodName, Url, HttpStatusCodeForLog (Result->StatusCode), Result->HeaderCount, ContentLength);
  LogHttpHeaders (RequestId, "response", Result->HeaderCount, Result->Headers);
  LocationHeader = HttpFindHeader (Result->HeaderCount, Result->Headers, HTTP_HEADER_LOCATION);
  if (LocationHeader != NULL) {
    LogMessage ("INFO", "http.response.header request_id=%u name=Location value=%a", RequestId, LocationHeader->FieldValue);
  }

  RetryAfterHeader = HttpFindHeader (Result->HeaderCount, Result->Headers, "Retry-After");
  if (RetryAfterHeader != NULL) {
    LogMessage ("INFO", "http.response.header request_id=%u name=Retry-After value=%a", RequestId, RetryAfterHeader->FieldValue);
  }

  if (ContentLength > MAX_RESPONSE_SIZE) {
    Status = EFI_BAD_BUFFER_SIZE;
    LogMessage ("ERROR", "http.response.body.failed request_id=%u stage=size_limit expected_bytes=%u limit_bytes=%u status=%r", RequestId, ContentLength, MAX_RESPONSE_SIZE, Status);
    goto Done;
  }

  if (ContentLength != 0) {
    Result->Body = AllocateZeroPool (ContentLength + 1);
    if (Result->Body == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
      goto Done;
    }

    Current = 0;
    ResponseMessage.Data.Response = NULL;
    while (Current < ContentLength) {
      ResponseMessage.Body       = Result->Body + Current;
      ResponseMessage.BodyLength = ContentLength - Current;
      ZeroMem (&ResponseToken, sizeof (ResponseToken));
      ResponseToken.Message = &ResponseMessage;
      Status = gBS->CreateEvent (0, 0, NULL, NULL, &ResponseToken.Event);
      if (EFI_ERROR (Status)) {
        goto Done;
      }

      ResponseToken.Status = EFI_NOT_READY;
      Status = Session->Http->Response (Session->Http, &ResponseToken);
      if (!EFI_ERROR (Status)) {
        Status = WaitForToken (Session->Http, ResponseToken.Event, TimeoutMs);
      }

      if (!EFI_ERROR (Status)) {
        Status = ResponseToken.Status;
      }

      gBS->CloseEvent (ResponseToken.Event);
      if (EFI_ERROR (Status) || (ResponseMessage.BodyLength == 0)) {
        if (!EFI_ERROR (Status)) {
          Status = EFI_PROTOCOL_ERROR;
        }

        LogMessage ("ERROR", "http.response.body.failed request_id=%u stage=receive expected_bytes=%u received_bytes=%u status=%r token_status=%r", RequestId, ContentLength, Current, Status, ResponseToken.Status);
        goto Done;
      }

      Current += ResponseMessage.BodyLength;
    }

    Result->BodySize = Current;
  }

  LogMessage ("INFO", "http.response.complete request_id=%u phase=%a operation=%a attempt=%u method=%a url=%a status=%u body_bytes=%u", RequestId, Phase, Operation, Attempt, MethodName, Url, HttpStatusCodeForLog (Result->StatusCode), Result->BodySize);

Done:
  if (RequestMessage.Headers != NULL) {
    HttpFreeHeaderFields (RequestMessage.Headers, RequestMessage.HeaderCount);
  }

  FreePool (UnicodeUrl);
  return Status;
}

STATIC
VOID
FreeHttpResponse (
  IN OUT HTTP_RESPONSE  *Response
  )
{
  if (Response->Headers != NULL) {
    HttpFreeHeaderFields (Response->Headers, Response->HeaderCount);
  }

  if (Response->Body != NULL) {
    FreePool (Response->Body);
  }

  ZeroMem (Response, sizeof (*Response));
}

STATIC
EFI_STATUS
BuildJson (
  IN CLIENT_CONFIG  *Config,
  IN BOOLEAN        Bootstrap,
  OUT CHAR8         **Json,
  OUT UINTN         *JsonSize
  )
{
  UINTN  Size;

  if (Bootstrap) {
    Size = AsciiStrSize (Config->HttpsThumbprint) + AsciiStrSize (Config->OwnerThumbprint) + 96;
    *Json = AllocateZeroPool (Size);
    if (*Json != NULL) {
      AsciiSPrint (*Json, Size, "{\"DdsEncryptionCertificateThumbprint\":\"%a\",\"DdsWildcardCertificateThumbprint\":\"%a\"}", Config->HttpsThumbprint, Config->OwnerThumbprint);
    }
  } else {
    Size = AsciiStrSize (Config->Manufacturer) + AsciiStrSize (Config->Model) + AsciiStrSize (Config->SerialNumber) +
           AsciiStrSize (Config->OwnerThumbprint) + AsciiStrSize (Config->TenantId) + AsciiStrSize (Config->RegistrationId) + 192;
    *Json = AllocateZeroPool (Size);
    if (*Json != NULL) {
      AsciiSPrint (*Json, Size, "{\"OemManufacturer\":\"%a\",\"ModelName\":\"%a\",\"SerialNumber\":\"%a\",\"DdsWildcardCertificateThumbprint\":\"%a\",\"TenantId\":\"%a\",\"RegistrationId\":\"%a\"}", Config->Manufacturer, Config->Model, Config->SerialNumber, Config->OwnerThumbprint, Config->TenantId, Config->RegistrationId);
    }
  }

  if (*Json == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  *JsonSize = AsciiStrLen (*Json);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
RunAsyncPhase (
  IN HTTP_SESSION   *Session,
  IN CONST CHAR8    *Phase,
  IN CONST CHAR8    *Url,
  IN CONST CHAR8    *Body,
  IN UINTN          BodySize,
  IN UINT32         TimeoutMs,
  OUT BOOLEAN       *ServerReached,
  OUT HTTP_RESPONSE *FinalResponse
  )
{
  HTTP_RESPONSE   Response;
  EFI_HTTP_HEADER *Location;
  EFI_HTTP_HEADER *RetryAfter;
  CHAR8           *PollUrl;
  EFI_STATUS      Status;
  UINTN           Attempt;
  UINTN           Poll;
  UINTN           Delay;

  //
  // Step 1. POST the request.  Like ProcessHttpRequestInternal in DfciRequest.c,
  // retry on HTTP 429 (Too Many Requests), honoring the Retry-After header.
  //
  ZeroMem (&Response, sizeof (Response));
  for (Attempt = 0; Attempt < 6; Attempt++) {
    ZeroMem (&Response, sizeof (Response));
    Status = HttpTransaction (Session, Phase, "submit", Attempt + 1, HttpMethodPost, Url, Body, BodySize, TimeoutMs, &Response);
    if (EFI_ERROR (Status)) {
      LogMessage ("ERROR", "%a.post.failed efi=%r http=%u", Phase, Status, HttpStatusCodeForLog (Response.StatusCode));
      FreeHttpResponse (&Response);
      return Status;
    }

    if (Response.StatusCode == HTTP_STATUS_202_ACCEPTED) {
      break;
    }

    if (Response.StatusCode != HTTP_STATUS_429_TOO_MANY_REQUESTS) {
      LogMessage ("ERROR", "%a.post.failed efi=%r http=%u", Phase, EFI_PROTOCOL_ERROR, HttpStatusCodeForLog (Response.StatusCode));
      FreeHttpResponse (&Response);
      return EFI_PROTOCOL_ERROR;
    }

    Delay      = 1;
    RetryAfter = HttpFindHeader (Response.HeaderCount, Response.Headers, "Retry-After");
    if (RetryAfter != NULL) {
      Delay = AsciiStrDecimalToUintn (RetryAfter->FieldValue);
      if (Delay < 1) { Delay = 1; }
      if (Delay > 24) { Delay = 24; }
    }

    LogMessage ("INFO", "%a.post.retry attempt=%u http=%u delay_seconds=%u", Phase, Attempt + 1, HttpStatusCodeForLog (Response.StatusCode), Delay);
    FreeHttpResponse (&Response);
    gBS->Stall ((UINTN)Delay * 1000000);
  }

  if (Response.StatusCode != HTTP_STATUS_202_ACCEPTED) {
    LogMessage ("ERROR", "%a.post.failed efi=%r http=%u", Phase, EFI_PROTOCOL_ERROR, HttpStatusCodeForLog (Response.StatusCode));
    FreeHttpResponse (&Response);
    return EFI_PROTOCOL_ERROR;
  }

  //
  // The server accepted the request, so it is reachable on this NIC.  Match the
  // DfciRequest.c DoneProcessing behavior of not trying additional NICs after this.
  //
  if (ServerReached != NULL) {
    *ServerReached = TRUE;
  }

  Location = HttpFindHeader (Response.HeaderCount, Response.Headers, HTTP_HEADER_LOCATION);
  if (Location == NULL) {
    LogMessage ("ERROR", "%a.post.missing_location", Phase);
    FreeHttpResponse (&Response);
    return EFI_PROTOCOL_ERROR;
  }

  PollUrl = AllocateCopyPool (AsciiStrSize (Location->FieldValue), Location->FieldValue);
  FreeHttpResponse (&Response);
  if (PollUrl == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  for (Poll = 0; Poll < 60; Poll++) {
    ZeroMem (&Response, sizeof (Response));
    Status = HttpTransaction (Session, Phase, "poll", Poll + 1, HttpMethodGet, PollUrl, NULL, 0, TimeoutMs, &Response);
    if (EFI_ERROR (Status)) {
      break;
    }

    if (Response.StatusCode == HTTP_STATUS_200_OK) {
      *FinalResponse = Response;
      LogMessage ("INFO", "%a.complete polls=%u body_bytes=%u", Phase, Poll + 1, Response.BodySize);
      FreePool (PollUrl);
      return EFI_SUCCESS;
    }

    if ((Response.StatusCode != HTTP_STATUS_202_ACCEPTED) && (Response.StatusCode != HTTP_STATUS_429_TOO_MANY_REQUESTS)) {
      Status = EFI_PROTOCOL_ERROR;
      break;
    }

    Delay = 1;
    Location = HttpFindHeader (Response.HeaderCount, Response.Headers, "Retry-After");
    if ((Response.StatusCode == HTTP_STATUS_429_TOO_MANY_REQUESTS) && (Location != NULL)) {
      Delay = AsciiStrDecimalToUintn (Location->FieldValue);
      if (Delay < 1) { Delay = 1; }
      if (Delay > 24) { Delay = 24; }
    }

    LogMessage ("INFO", "%a.poll.retry poll=%u http=%u delay_seconds=%u", Phase, Poll + 1, HttpStatusCodeForLog (Response.StatusCode), Delay);
    FreeHttpResponse (&Response);
    gBS->Stall ((UINTN)Delay * 1000000);
  }

  LogMessage ("ERROR", "%a.poll.failed efi=%r http=%u", Phase, Status, HttpStatusCodeForLog (Response.StatusCode));
  FreeHttpResponse (&Response);
  FreePool (PollUrl);
  return EFI_ERROR (Status) ? Status : EFI_TIMEOUT;
}

STATIC
EFI_STATUS
ExtractBootstrapPacket (
  IN HTTP_RESPONSE  *Response,
  IN CONST CHAR8    *PacketName,
  OUT UINT8         **Packet,
  OUT UINTN         *PacketSize
  )
{
  CHAR8       Pattern[80];
  CHAR8       *Encoded;
  CHAR8       *End;
  UINTN       EncodedSize;
  EFI_STATUS  Status;

  *Packet     = NULL;
  *PacketSize = 0;
  AsciiSPrint (Pattern, sizeof (Pattern), "\"%a\"", PacketName);
  Encoded = AsciiStrStr ((CHAR8 *)Response->Body, Pattern);
  if (Encoded == NULL) {
    return EFI_NOT_FOUND;
  }

  Encoded += AsciiStrLen (Pattern);
  while ((*Encoded == ' ') || (*Encoded == '\t') || (*Encoded == '\r') || (*Encoded == '\n')) {
    Encoded++;
  }

  if (*Encoded++ != ':') {
    return EFI_COMPROMISED_DATA;
  }

  while ((*Encoded == ' ') || (*Encoded == '\t') || (*Encoded == '\r') || (*Encoded == '\n')) {
    Encoded++;
  }

  if (AsciiStrnCmp (Encoded, "null", 4) == 0) {
    End = Encoded + 4;
    while ((*End == ' ') || (*End == '\t') || (*End == '\r') || (*End == '\n')) {
      End++;
    }

    return ((*End == ',') || (*End == '}')) ? EFI_NOT_FOUND : EFI_COMPROMISED_DATA;
  }

  if (*Encoded++ != '"') {
    return EFI_COMPROMISED_DATA;
  }

  End = Encoded;
  while ((*End != '\0') && (*End != '"')) {
    if (*End == '\\') {
      return EFI_UNSUPPORTED;
    }

    End++;
  }

  EncodedSize = (UINTN)(End - Encoded);
  if ((*End != '"') || (EncodedSize == 0)) {
    return EFI_COMPROMISED_DATA;
  }

  End++;
  while ((*End == ' ') || (*End == '\t') || (*End == '\r') || (*End == '\n')) {
    End++;
  }

  if ((*End != ',') && (*End != '}')) {
    return EFI_COMPROMISED_DATA;
  }

  Status = Base64Decode (Encoded, EncodedSize, NULL, PacketSize);
  if ((Status != EFI_BUFFER_TOO_SMALL) || (*PacketSize == 0) || (*PacketSize > MAX_BOOTSTRAP_PACKET_SIZE)) {
    return EFI_COMPROMISED_DATA;
  }

  *Packet = AllocatePool (*PacketSize);
  if (*Packet == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = Base64Decode (Encoded, EncodedSize, *Packet, PacketSize);
  if (EFI_ERROR (Status)) {
    FreePool (*Packet);
    *Packet = NULL;
  }

  return Status;
}

STATIC
EFI_STATUS
GetSettingsPayload (
  IN UINT8       *Packet,
  IN UINTN       PacketSize,
  OUT CHAR8      **Payload,
  OUT UINTN      *PayloadSize
  )
{
  UINT16  Offset;
  UINT16  Size;

  if ((PacketSize < 18) || (CompareMem (Packet, "MSSA", 4) != 0)) {
    return EFI_COMPROMISED_DATA;
  }

  if (Packet[4] == 1) {
    if (PacketSize < 22) {
      return EFI_COMPROMISED_DATA;
    }

    CopyMem (&Size, Packet + 20, sizeof (Size));
    Offset = 22;
  } else if (Packet[4] == 2) {
    if (PacketSize < 22) {
      return EFI_COMPROMISED_DATA;
    }

    CopyMem (&Size, Packet + 18, sizeof (Size));
    CopyMem (&Offset, Packet + 20, sizeof (Offset));
  } else {
    return EFI_UNSUPPORTED;
  }

  if ((Offset > PacketSize) || (Size > PacketSize - Offset)) {
    return EFI_COMPROMISED_DATA;
  }

  *Payload     = (CHAR8 *)(Packet + Offset);
  *PayloadSize = Size;
  while ((*PayloadSize > 0) && ((*Payload)[*PayloadSize - 1] == '\0')) {
    (*PayloadSize)--;
  }

  return EFI_SUCCESS;
}

STATIC
CHAR8 *
FindBounded (
  IN CHAR8        *Buffer,
  IN UINTN        BufferSize,
  IN CONST CHAR8  *Needle
  )
{
  UINTN  NeedleSize;
  UINTN  Index;

  NeedleSize = AsciiStrLen (Needle);
  if (NeedleSize > BufferSize) {
    return NULL;
  }

  for (Index = 0; Index <= BufferSize - NeedleSize; Index++) {
    if (CompareMem (Buffer + Index, Needle, NeedleSize) == 0) {
      return Buffer + Index;
    }
  }

  return NULL;
}

STATIC
EFI_STATUS
ApplyXmlStringSetting (
  IN CHAR8          *Xml,
  IN UINTN          XmlSize,
  IN CONST CHAR8    *Id,
  IN OUT CHAR8      **Destination
  )
{
  CHAR8  Pattern[96];
  CHAR8  *IdPosition;
  CHAR8  *Value;
  CHAR8  *End;
  UINTN  Remaining;

  AsciiSPrint (Pattern, sizeof (Pattern), "<Id>%a</Id>", Id);
  IdPosition = FindBounded (Xml, XmlSize, Pattern);
  if (IdPosition == NULL) {
    return EFI_NOT_FOUND;
  }

  Remaining = XmlSize - (UINTN)(IdPosition - Xml);
  Value     = FindBounded (IdPosition, Remaining, "<Value>");
  if (Value == NULL) {
    return EFI_COMPROMISED_DATA;
  }

  Value    += sizeof ("<Value>") - 1;
  Remaining = XmlSize - (UINTN)(Value - Xml);
  End       = FindBounded (Value, Remaining, "</Value>");
  if (End == NULL) {
    return EFI_COMPROMISED_DATA;
  }

  return ReplaceString (Destination, Value, (UINTN)(End - Value), Id);
}

STATIC
EFI_STATUS
ApplyXmlCertificateSetting (
  IN CHAR8              *Xml,
  IN UINTN              XmlSize,
  IN OUT CLIENT_CONFIG  *Config,
  IN CONST CHAR16       *OutputDir
  )
{
  CHAR8       *IdPosition;
  CHAR8       *Value;
  CHAR8       *End;
  UINT8       *Certificate;
  UINTN       EncodedSize;
  UINTN       CertificateSize;
  UINTN       Remaining;
  CHAR16      Path[256];
  EFI_STATUS  Status;

  IdPosition = FindBounded (Xml, XmlSize, "<Id>" HTTPS_CERT_ID "</Id>");
  if (IdPosition == NULL) {
    return EFI_NOT_FOUND;
  }

  Remaining = XmlSize - (UINTN)(IdPosition - Xml);
  Value     = FindBounded (IdPosition, Remaining, "<Value>");
  if (Value == NULL) {
    return EFI_COMPROMISED_DATA;
  }

  Value      += sizeof ("<Value>") - 1;
  Remaining   = XmlSize - (UINTN)(Value - Xml);
  End         = FindBounded (Value, Remaining, "</Value>");
  if (End == NULL) {
    return EFI_COMPROMISED_DATA;
  }

  EncodedSize     = (UINTN)(End - Value);
  CertificateSize = 0;
  Status = Base64Decode (Value, EncodedSize, NULL, &CertificateSize);
  if ((Status != EFI_BUFFER_TOO_SMALL) || (CertificateSize == 0) || (CertificateSize > MAX_SETTING_VALUE_SIZE)) {
    return EFI_COMPROMISED_DATA;
  }

  Certificate = AllocatePool (CertificateSize);
  if (Certificate == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = Base64Decode (Value, EncodedSize, Certificate, &CertificateSize);
  if (EFI_ERROR (Status)) {
    FreePool (Certificate);
    return Status;
  }

  UnicodeSPrint (Path, sizeof (Path), L"%s\\bootstrap-https-certificate.der", OutputDir);
  WriteArtifact (Path, Certificate, CertificateSize);
  if (Config->HttpsCaCertData != NULL) {
    FreePool (Config->HttpsCaCertData);
  }

  //
  // Staged here and installed by InstallRecoveryCaCertificate immediately
  // before the recovery request; replaces any input certificate.
  //
  Config->HttpsCaCertData     = Certificate;
  Config->HttpsCaCertDataSize = CertificateSize;
  Config->HttpsCaCertSource   = "bootstrap";
  LogMessage ("INFO", "bootstrap.setting.applied id=%a certificate_bytes=%u staged_for_recovery", HTTPS_CERT_ID, CertificateSize);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
CheckTransitionTarget (
  IN CONST CHAR8  *Target,
  IN UINTN        TargetSize,
  IN CONST CHAR8  *ConfiguredValue,
  IN CONST CHAR8  *FieldName
  )
{
  UINTN  Length;

  Length = AsciiStrnLenS (Target, TargetSize);
  if ((TargetSize == 0) || (Length != TargetSize - 1)) {
    LogMessage ("ERROR", "bootstrap.transition.target.invalid field=%a", FieldName);
    return EFI_COMPROMISED_DATA;
  }

  // Empty DFCI target strings are wildcards, not missing device identifiers.
  if (Length == 0) {
    return EFI_SUCCESS;
  }

  if ((Length != AsciiStrLen (ConfiguredValue)) ||
      (CompareMem (Target, ConfiguredValue, Length) != 0))
  {
    LogMessage ("ERROR", "bootstrap.transition.target.mismatch field=%a", FieldName);
    return EFI_ABORTED;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ApplyBootstrapTransition (
  IN HTTP_RESPONSE     *Response,
  IN CONST CHAR8       *PacketName,
  IN OUT CLIENT_CONFIG *Config,
  IN CONST CHAR16      *OutputDir,
  OUT BOOLEAN          *ConfigChanged
  )
{
  DFCI_SIGNER_PROVISION_APPLY_VAR  Provision;
  DFCI_PACKET_HEADER             *Header;
  UINT8                          *Packet;
  UINTN                          PacketSize;
  UINT8                          Digest[SHA1_DIGEST_SIZE];
  CHAR8                          Thumbprint[(SHA1_DIGEST_SIZE * 2) + 1];
  CONST CHAR8                    *Hex;
  UINTN                          Index;
  UINTN                          SignatureOffset;
  WIN_CERTIFICATE                Signature;
  UINT8                          *Certificate;
  UINT8                          *X509;
  CHAR16                         Path[256];
  EFI_STATUS                     Status;

  *ConfigChanged = FALSE;
  Status = ExtractBootstrapPacket (Response, PacketName, &Packet, &PacketSize);
  if (Status == EFI_NOT_FOUND) {
    LogMessage ("INFO", "bootstrap.transition.absent packet=%a", PacketName);
    return EFI_SUCCESS;
  }

  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "bootstrap.transition.decode packet=%a status=%r", PacketName, Status);
    return Status;
  }

  UnicodeSPrint (Path, sizeof (Path), L"%s\\bootstrap-%a.bin", OutputDir, PacketName);
  WriteArtifact (Path, Packet, PacketSize);
  Status = EFI_COMPROMISED_DATA;
  if (PacketSize < sizeof (Provision)) {
    goto Done;
  }

  CopyMem (&Provision, Packet, sizeof (Provision));
  Header = &Provision.Header;
  if (Header->Sig.Hdr.Signature != DFCI_IDENTITY_APPLY_VAR_SIGNATURE) {
    goto Done;
  }

  if (Header->Sig.Version != DFCI_IDENTITY_VAR_VERSION) {
    Status = EFI_INCOMPATIBLE_VERSION;
    goto Done;
  }

  if ((Header->rsvd2 != 0) || (Header->rsvd3 != 0) || (Provision.Rsvd != 0) ||
      (Provision.Version < Provision.LSV) ||
      (Header->Identity < DFCI_SIGNER_PROVISION_IDENTITY_OWNER) ||
      (Header->Identity > DFCI_SIGNER_PROVISION_IDENTITY_ZTD) ||
      (Header->SystemMfgOffset < sizeof (Provision)) ||
      (Header->SystemMfgOffset >= Header->SystemProductOffset) ||
      (Header->SystemProductOffset >= Header->SystemSerialOffset) ||
      (Header->SystemSerialOffset >= Header->PayloadOffset) ||
      (Header->PayloadOffset > PacketSize) ||
      (Header->PayloadSize > PacketSize - Header->PayloadOffset))
  {
    goto Done;
  }

  SignatureOffset = Header->PayloadOffset + Header->PayloadSize;
  for (Index = 0; Index < ((Header->PayloadSize == 0) ? 1U : 2U); Index++) {
    if (PacketSize - SignatureOffset < sizeof (Signature)) {
      goto Done;
    }

    CopyMem (&Signature, Packet + SignatureOffset, sizeof (Signature));
    if ((Signature.dwLength < sizeof (Signature)) ||
        (Signature.dwLength > PacketSize - SignatureOffset))
    {
      goto Done;
    }

    SignatureOffset += Signature.dwLength;
  }

  if (SignatureOffset != PacketSize) {
    goto Done;
  }

  Status = CheckTransitionTarget (
             (CHAR8 *)Packet + Header->SystemMfgOffset,
             Header->SystemProductOffset - Header->SystemMfgOffset,
             Config->Manufacturer,
             "manufacturer"
             );
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  Status = CheckTransitionTarget (
             (CHAR8 *)Packet + Header->SystemProductOffset,
             Header->SystemSerialOffset - Header->SystemProductOffset,
             Config->Model,
             "model"
             );
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  Status = CheckTransitionTarget (
             (CHAR8 *)Packet + Header->SystemSerialOffset,
             Header->PayloadOffset - Header->SystemSerialOffset,
             Config->SerialNumber,
             "serial_number"
             );
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  LogMessage ("WARN", "bootstrap.transition.validation=structural-only signature_not_trusted packet=%a identity=%u", PacketName, Header->Identity);
  if (Header->Identity != DFCI_SIGNER_PROVISION_IDENTITY_OWNER) {
    LogMessage ("INFO", "bootstrap.transition.no_owner_update packet=%a identity=%u", PacketName, Header->Identity);
    goto Done;
  }

  // Unenrollment cannot supply the owner thumbprint required by recovery.
  if (Header->PayloadSize == 0) {
    LogMessage ("ERROR", "bootstrap.transition.owner_unenrollment.unsupported packet=%a", PacketName);
    Status = EFI_UNSUPPORTED;
    goto Done;
  }

  Certificate = Packet + Header->PayloadOffset;
  if (!X509ConstructCertificate (Certificate, Header->PayloadSize, &X509)) {
    LogMessage ("ERROR", "bootstrap.transition.owner_certificate.invalid packet=%a", PacketName);
    Status = EFI_COMPROMISED_DATA;
    goto Done;
  }

  X509Free (X509);
  if (!Sha1HashAll (Certificate, Header->PayloadSize, Digest)) {
    LogMessage ("ERROR", "bootstrap.transition.owner_thumbprint.failed packet=%a", PacketName);
    Status = EFI_ABORTED;
    goto Done;
  }

  Hex = "0123456789ABCDEF";
  for (Index = 0; Index < sizeof (Digest); Index++) {
    Thumbprint[Index * 2]     = Hex[Digest[Index] >> 4];
    Thumbprint[Index * 2 + 1] = Hex[Digest[Index] & 0xF];
  }

  Thumbprint[sizeof (Thumbprint) - 1] = '\0';
  if (AsciiStriCmp (Config->OwnerThumbprint, Thumbprint) == 0) {
    LogMessage ("INFO", "bootstrap.transition.owner_thumbprint.unchanged packet=%a", PacketName);
    goto Done;
  }

  Status = ReplaceString (&Config->OwnerThumbprint, Thumbprint, sizeof (Thumbprint) - 1, "owner_cert_thumbprint");
  if (!EFI_ERROR (Status)) {
    *ConfigChanged = TRUE;
    UnicodeSPrint (Path, sizeof (Path), L"%s\\bootstrap-%a-owner-cert.der", OutputDir, PacketName);
    WriteArtifact (Path, Certificate, Header->PayloadSize);
  }

Done:
  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "bootstrap.transition.failed packet=%a status=%r", PacketName, Status);
  }

  FreePool (Packet);
  return Status;
}

STATIC
EFI_STATUS
ApplyBootstrapSettings (
  IN HTTP_RESPONSE  *Response,
  IN OUT CLIENT_CONFIG *Config,
  IN CONST CHAR16   *OutputDir,
  OUT BOOLEAN      *TransitionChangedConfig
  )
{
  UINT8       *Packet;
  UINTN       PacketSize;
  CHAR8       *Xml;
  UINTN       XmlSize;
  CHAR16      Path[256];
  EFI_STATUS  Status;
  BOOLEAN     Changed;

  *TransitionChangedConfig = FALSE;
  Status = ApplyBootstrapTransition (Response, "TransitionPacket1", Config, OutputDir, &Changed);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  *TransitionChangedConfig = Changed;
  Status = ApplyBootstrapTransition (Response, "TransitionPacket2", Config, OutputDir, &Changed);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  *TransitionChangedConfig = *TransitionChangedConfig || Changed;
  Status = ExtractBootstrapPacket (Response, "SettingsPacket", &Packet, &PacketSize);
  if (Status == EFI_NOT_FOUND) {
    LogMessage ("INFO", "bootstrap.settings.absent");
    return EFI_SUCCESS;
  }

  if (EFI_ERROR (Status)) {
    LogMessage ("ERROR", "bootstrap.settings.decode status=%r", Status);
    return Status;
  }

  UnicodeSPrint (Path, sizeof (Path), L"%s\\bootstrap-settings-packet.bin", OutputDir);
  WriteArtifact (Path, Packet, PacketSize);
  Status = GetSettingsPayload (Packet, PacketSize, &Xml, &XmlSize);
  if (EFI_ERROR (Status)) {
    FreePool (Packet);
    return Status;
  }

  UnicodeSPrint (Path, sizeof (Path), L"%s\\bootstrap-settings.xml", OutputDir);
  WriteArtifact (Path, Xml, XmlSize);
  LogMessage ("WARN", "bootstrap.settings.validation=structural-only signature_not_trusted");
  Status = ApplyXmlStringSetting (Xml, XmlSize, RECOVERY_URL_ID, &Config->RecoveryUrl);
  if ((Status != EFI_SUCCESS) && (Status != EFI_NOT_FOUND)) {
    goto Done;
  }

  Status = ApplyXmlStringSetting (Xml, XmlSize, BOOTSTRAP_URL_ID, &Config->BootstrapUrl);
  if ((Status != EFI_SUCCESS) && (Status != EFI_NOT_FOUND)) {
    goto Done;
  }

  Status = ApplyXmlStringSetting (Xml, XmlSize, REGISTRATION_ID_ID, &Config->RegistrationId);
  if ((Status != EFI_SUCCESS) && (Status != EFI_NOT_FOUND)) {
    goto Done;
  }

  Status = ApplyXmlStringSetting (Xml, XmlSize, TENANT_ID_ID, &Config->TenantId);
  if ((Status != EFI_SUCCESS) && (Status != EFI_NOT_FOUND)) {
    goto Done;
  }

  Status = ApplyXmlCertificateSetting (Xml, XmlSize, Config, OutputDir);
  if (Status == EFI_NOT_FOUND) {
    Status = EFI_SUCCESS;
  }

Done:
  FreePool (Packet);
  return Status;
}

STATIC
EFI_STATUS
RunClientOnNic (
  IN EFI_HANDLE      NicHandle,
  IN CLIENT_CONFIG   *Config,
  OUT BOOLEAN        *ServerReached
  )
{
  HTTP_SESSION  Session;
  HTTP_RESPONSE Response;
  CHAR8         *Json;
  UINTN         JsonSize;
  CHAR16        Path[256];
  EFI_STATUS    Status;
  BOOLEAN       TransitionChangedConfig;
  UINTN         BootstrapPass;

  Status = WaitForIpv4Mapping (NicHandle, Config->TimeoutMs);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = CreateHttpSession (NicHandle, Config->TimeoutMs, &Session);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  BootstrapPass = 0;
  do {
    BootstrapPass++;
    LogMessage ("INFO", "bootstrap.pass.start pass=%u", BootstrapPass);
    Status = BuildJson (Config, TRUE, &Json, &JsonSize);
    if (EFI_ERROR (Status)) {
      goto Done;
    }

    UnicodeSPrint (Path, sizeof (Path), L"%s\\bootstrap-request.json", Config->OutputDir);
    WriteArtifact (Path, Json, JsonSize);
    UnicodeSPrint (Path, sizeof (Path), L"%s\\bootstrap-%u-request.json", Config->OutputDir, BootstrapPass);
    WriteArtifact (Path, Json, JsonSize);
    ZeroMem (&Response, sizeof (Response));
    Status = RunAsyncPhase (&Session, "bootstrap", Config->BootstrapUrl, Json, JsonSize, Config->TimeoutMs, ServerReached, &Response);
    FreePool (Json);
    if (EFI_ERROR (Status)) {
      goto Done;
    }

    UnicodeSPrint (Path, sizeof (Path), L"%s\\bootstrap-response.json", Config->OutputDir);
    WriteArtifact (Path, Response.Body, Response.BodySize);
    UnicodeSPrint (Path, sizeof (Path), L"%s\\bootstrap-%u-response.json", Config->OutputDir, BootstrapPass);
    WriteArtifact (Path, Response.Body, Response.BodySize);
    Status = ApplyBootstrapSettings (&Response, Config, Config->OutputDir, &TransitionChangedConfig);
    FreeHttpResponse (&Response);
    if (EFI_ERROR (Status)) {
      goto Done;
    }

    LogMessage ("INFO", "bootstrap.pass.complete pass=%u transition_changed_config=%u", BootstrapPass, TransitionChangedConfig);
    if (TransitionChangedConfig) {
      if (BootstrapPass >= MAX_BOOTSTRAP_PASSES) {
        LogMessage ("ERROR", "bootstrap.pass.limit_reached passes=%u configuration_not_stable", BootstrapPass);
        Status = EFI_ABORTED;
        goto Done;
      }

      DestroyHttpSession (&Session);
      Status = CreateHttpSession (NicHandle, Config->TimeoutMs, &Session);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    }
  } while (TransitionChangedConfig);

  if (Config->RecoveryUrl == NULL) {
    LogMessage ("ERROR", "recovery.configuration missing_recovery_url");
    Status = EFI_INVALID_PARAMETER;
    goto Done;
  }

  DestroyHttpSession (&Session);
  //
  // The recovery endpoint is HTTPS; its CA must be installed before the new
  // HTTP child is created so HttpDxe loads it into the TLS session.
  //
  Status = InstallRecoveryCaCertificate (Config);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = CreateHttpSession (NicHandle, Config->TimeoutMs, &Session);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = BuildJson (Config, FALSE, &Json, &JsonSize);
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  UnicodeSPrint (Path, sizeof (Path), L"%s\\recovery-request.json", Config->OutputDir);
  WriteArtifact (Path, Json, JsonSize);
  ZeroMem (&Response, sizeof (Response));
  Status = RunAsyncPhase (&Session, "recovery", Config->RecoveryUrl, Json, JsonSize, Config->TimeoutMs, ServerReached, &Response);
  FreePool (Json);
  if (!EFI_ERROR (Status)) {
    UnicodeSPrint (Path, sizeof (Path), L"%s\\recovery-response.json", Config->OutputDir);
    WriteArtifact (Path, Response.Body, Response.BodySize);
    LogMessage ("INFO", "recovery.packet.capture_only no DFCI state was read or modified");
    FreeHttpResponse (&Response);
  }

Done:
  DestroyHttpSession (&Session);
  return Status;
}

STATIC
VOID
FreeConfig (
  IN OUT CLIENT_CONFIG  *Config
  )
{
  VOID   **Fields;
  UINTN  Index;

  Fields = (VOID **)Config;
  for (Index = 0; Index < 13; Index++) {
    if (Fields[Index] != NULL) {
      FreePool (Fields[Index]);
    }
  }

  if (Config->CipherIds != NULL) {
    FreePool (Config->CipherIds);
  }

  if (Config->HttpsCaCertData != NULL) {
    FreePool (Config->HttpsCaCertData);
  }

  ZeroMem (Config, sizeof (*Config));
}

EFI_STATUS
EFIAPI
DfciRecoveryClientEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CLIENT_CONFIG                   Config;
  SAVED_VARIABLE                  SavedCiphers;
  SAVED_VARIABLE                  SavedCa;
  EFI_HANDLE                      *NicHandles;
  UINTN                           NicCount;
  UINTN                           NicIndex;
  BOOLEAN                         ServerReached;
  CHAR16                          LogPath[256];
  SHELL_FILE_HANDLE               OutputDirectory;
  EFI_STATUS                      Status;

  Status = ShellInitialize ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ParseCommandLine (&Config);
  if (Status == EFI_ABORTED) {
    return EFI_SUCCESS;
  }

  if (EFI_ERROR (Status)) {
    PrintUsage ();
    return Status;
  }

  OutputDirectory = NULL;
  Status = ShellCreateDirectory (Config.OutputDir, &OutputDirectory);
  if (EFI_ERROR (Status)) {
    Status = ShellOpenFileByName (Config.OutputDir, &OutputDirectory, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, EFI_FILE_DIRECTORY);
  }

  if (EFI_ERROR (Status)) {
    AsciiPrint ("Unable to create or open output directory %s: %r\n", Config.OutputDir, Status);
    FreeConfig (&Config);
    return Status;
  }

  ShellCloseFile (&OutputDirectory);
  UnicodeSPrint (LogPath, sizeof (LogPath), L"%s\\events.jsonl", Config.OutputDir);
  Status = ShellOpenFileByName (LogPath, &mLogFile, EFI_FILE_MODE_CREATE | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (Status)) {
    ShellSetFilePosition (mLogFile, 0);
  }

  LogMessage ("INFO", "client.start version=%a tls_version=TLSv1.2 timeout_ms=%u", APP_VERSION, Config.TimeoutMs);
  LogMessage ("INFO", "config bootstrap_url=%a recovery_url=%a tenant_id=%a registration_id=%a manufacturer=%a model=%a serial=%a", Config.BootstrapUrl, Config.RecoveryUrl, Config.TenantId, Config.RegistrationId, Config.Manufacturer, Config.Model, Config.SerialNumber);
  ZeroMem (&SavedCiphers, sizeof (SavedCiphers));
  ZeroMem (&SavedCa, sizeof (SavedCa));
  Status = InstallTlsConfiguration (&Config, &SavedCiphers, &SavedCa);
  if (EFI_ERROR (Status)) {
    goto Done;
  }

  StartNetworking ();

  NicHandles = NULL;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiHttpServiceBindingProtocolGuid, NULL, &NicCount, &NicHandles);
  if (EFI_ERROR (Status) || (NicCount == 0)) {
    LogMessage ("ERROR", "network.no_http_nic status=%r", Status);
    goto Done;
  }

  Status = EFI_NOT_FOUND;
  for (NicIndex = 0; NicIndex < NicCount; NicIndex++) {
    ServerReached = FALSE;
    LogMessage ("INFO", "network.nic.begin index=%u total=%u", NicIndex, NicCount);
    Status = RunClientOnNic (NicHandles[NicIndex], &Config, &ServerReached);
    LogMessage (EFI_ERROR (Status) ? "WARN" : "INFO", "network.nic.end index=%u status=%r", NicIndex, Status);
    //
    // Match DfciRequest.c DoneProcessing: once a NIC has reached the server, do
    // not try other NICs even if the exchange failed (the failure is server-side).
    //
    if (!EFI_ERROR (Status) || ServerReached) {
      break;
    }
  }

  FreePool (NicHandles);

Done:
  RestoreVariable (EFI_TLS_CA_CERTIFICATE_VARIABLE, &gEfiTlsCaCertificateGuid, &SavedCa);
  RestoreVariable (EDKII_HTTP_TLS_CIPHER_LIST_VARIABLE, &gEdkiiHttpTlsCipherListGuid, &SavedCiphers);
  LogMessage (EFI_ERROR (Status) ? "ERROR" : "INFO", "client.complete status=%r", Status);
  if (mLogFile != NULL) {
    ShellCloseFile (&mLogFile);
  }

  FreeConfig (&Config);
  return Status;
}
