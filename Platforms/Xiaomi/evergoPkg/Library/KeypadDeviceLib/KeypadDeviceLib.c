#include <Uefi.h>

#include <Library/BaseMemoryLib.h>
#include <Library/BitmapLib.h>
#include <Library/KeypadDeviceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>

#include <Protocol/MtkGpio.h>
#include <Protocol/MtkPmic.h>

//
// evergo (MT6833) keys:
//   - Power and Volume Up are MT6359 PMIC keys (PWRKEY / HOMEKEY in TOPSTATUS)
//   - Volume Down is wired to the SoC keypad matrix at 0x10010000,
//     row 0 column 1 -> KPD_MEM bit 1 (active low), per the mainline DT.
//
#define EVERGO_KPD_BASE          0x10010000ULL
#define EVERGO_KPD_MEM           0x0004U
#define EVERGO_KPD_DEBOUNCE      0x0018U
#define EVERGO_KPD_SEL           0x0020U
//
// Mainline evergo DT's linux,keymap actually decodes to (row0,col0): the
// volume-down press clears KPD_MEM0 bit 0 (idle 0xFFFF -> pressed 0xFDFE).
//
#define EVERGO_KPD_VOL_DOWN_BIT  0U

MTK_GPIO_PROTOCOL *mGpioProtocol;
MTK_PMIC_PROTOCOL *mPmicProtocol;

typedef enum {
  KEY_TYPE_UNKNOWN,
  KEY_TYPE_GPIO,
  KEY_TYPE_PMIC,
  KEY_TYPE_KEYPAD,
} KEY_TYPE;

typedef struct {
  KEY_CONTEXT EfiKeyContext;
  KEY_TYPE    Type;
  UINT32      Pin;
} KEY_CONTEXT_PRIVATE;

UINTN gBitmapScanCodes[BITMAP_NUM_WORDS(0x18)]    = {0};
UINTN gBitmapUnicodeChars[BITMAP_NUM_WORDS(0x7f)] = {0};

EFI_KEY_DATA gKeyDataPowerDown      = {.Key = {.ScanCode = SCAN_RIGHT,}};
EFI_KEY_DATA gKeyDataPowerUp        = {.Key = {.ScanCode = SCAN_LEFT,}};
EFI_KEY_DATA gKeyDataPowerLongpress = {.Key = {.ScanCode = SCAN_ESC,}};

#define MS2NS(ms) (((UINT64)(ms)) * 1000000ULL)

STATIC
inline
VOID
KeySetState (
  UINT16  ScanCode,
  CHAR16  UnicodeChar,
  BOOLEAN Value)
{
  if (ScanCode && ScanCode < 0x18) {
    if (Value) {
      BitmapSet(gBitmapScanCodes, ScanCode);
    } else {
      BitmapClear(gBitmapScanCodes, ScanCode);
    }
  }

  if (UnicodeChar && UnicodeChar < 0x7f) {
    if (Value) {
      BitmapSet(gBitmapUnicodeChars, ScanCode);
    } else {
      BitmapClear(gBitmapUnicodeChars, ScanCode);
    }
  }
}

STATIC
inline
BOOLEAN
KeyGetState (
  UINT16 ScanCode,
  CHAR16 UnicodeChar)
{
  if (ScanCode && ScanCode < 0x18) {
    if (!BitmapTest(gBitmapScanCodes, ScanCode)) {
      return FALSE;
    }
  }

  if (UnicodeChar && UnicodeChar < 0x7f) {
    if (!BitmapTest(gBitmapUnicodeChars, ScanCode)) {
      return FALSE;
    }
  }

  return TRUE;
}

STATIC
inline
VOID
LibKeyInitializeKeyContext (KEY_CONTEXT *Context)
{
  SetMem(&Context->KeyData, sizeof(Context->KeyData), 0);

  Context->Time      = 0;
  Context->State     = KEYSTATE_RELEASED;
  Context->Repeat    = FALSE;
  Context->Longpress = FALSE;
}

STATIC
inline
VOID
LibKeyUpdateKeyStatus (
  KEY_CONTEXT       *Context,
  KEYPAD_RETURN_API *KeypadReturnApi,
  BOOLEAN            IsPressed,
  UINT64             Delta)
{
  // Keep Track of the Actual State
  KeySetState (Context->KeyData.Key.ScanCode, Context->KeyData.Key.UnicodeChar, IsPressed);

  // Update Key Time
  Context->Time += Delta;

  switch (Context->State) {
    case KEYSTATE_RELEASED:
      if (IsPressed) {
        // Change to Pressed
        Context->Time  = 0;
        Context->State = KEYSTATE_PRESSED;
      }

      break;

    case KEYSTATE_PRESSED:
      if (IsPressed) {
        // Key Repeat
        if (Context->Repeat && Context->Time >= MS2NS(100)) {
          KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &Context->KeyData);
          Context->Time   = 0;
          Context->Repeat = TRUE;
        } else if (!Context->Longpress && Context->Time >= MS2NS(500)) {
          // Handle Key Combos
          if (Context->KeyData.Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
            if (KeyGetState (SCAN_DOWN, 0)) {
              // Report SCAN_RIGHT
              KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &gKeyDataPowerDown);
            } else if (KeyGetState (SCAN_UP, 0)) {
              // Report SCAN_LEFT
              KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &gKeyDataPowerUp);
            } else {
              // Report SCAN_ESC
              KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &gKeyDataPowerLongpress);
            }
          } else { // Post first Keyrepeat Event
            // only Start Keyrepeat if we're not doing a Combo
            if (!KeyGetState (0, CHAR_CARRIAGE_RETURN)) {
              KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &Context->KeyData);
              Context->Time   = 0;
              Context->Repeat = TRUE;
            }
          }

          Context->Longpress = TRUE;
        }
      } else {
        if (!Context->Longpress) {
          // We Supressed Down, so Report it Now
          KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &Context->KeyData);
          Context->State = KEYSTATE_LONGPRESS_RELEASE;
        } else if (Context->Time >= MS2NS(10)) {
          // We Reported another Key Already
          Context->Time      = 0;
          Context->Repeat    = FALSE;
          Context->Longpress = FALSE;
          Context->State     = KEYSTATE_RELEASED;
        }
      }

      break;

    case KEYSTATE_LONGPRESS_RELEASE:
      // Change to Released
      Context->Time      = 0;
      Context->Repeat    = FALSE;
      Context->Longpress = FALSE;
      Context->State     = KEYSTATE_RELEASED;
      break;

    default:
      ASSERT(FALSE);
      break;
  }
}

STATIC KEY_CONTEXT_PRIVATE KeyContextVolumeUp;
STATIC KEY_CONTEXT_PRIVATE KeyContextVolumeDown;
STATIC KEY_CONTEXT_PRIVATE KeyContextPower;

STATIC KEY_CONTEXT_PRIVATE *KeyList[] = { &KeyContextVolumeUp, &KeyContextVolumeDown, &KeyContextPower };

STATIC
VOID
KeypadInitializeKeyContextPrivate (KEY_CONTEXT_PRIVATE *Context)
{
  Context->Type = KEY_TYPE_UNKNOWN;
  Context->Pin = 0;
}

STATIC
KEY_CONTEXT_PRIVATE*
KeypadKeyCodeToKeyContext (UINT32 KeyCode)
{
  if (KeyCode == 115) {
    return &KeyContextVolumeUp;
  } else if (KeyCode == 116) {
    return &KeyContextVolumeDown;
  } else if (KeyCode == 117) {
    return &KeyContextPower;
  }

  return NULL;
}

RETURN_STATUS
EFIAPI
KeypadDeviceConstructor ()
{
  EFI_STATUS           Status;
  KEY_CONTEXT_PRIVATE *StaticContext;
  UINTN                Index;

  // Reset all keys
  for (Index = 0; Index < (sizeof(KeyList) / sizeof(KeyList[0])); Index++) {
    KeypadInitializeKeyContextPrivate(KeyList[Index]);
  }

  // Locate Gpio Protocol (optional; only needed if GPIO keys are configured)
  Status = gBS->LocateProtocol (&gMediaTekGpioProtocolGuid, NULL, (VOID **)&mGpioProtocol);
  if (EFI_ERROR (Status)) {
    mGpioProtocol = NULL;
    DEBUG ((EFI_D_ERROR, "Failed to Locate GPIO Protocol! Status = %r\n", Status));
  }

  // Locate PMIC Protocol (optional; missing PMIC only disables PMIC keys)
  Status = gBS->LocateProtocol (&gMediaTekPmicProtocolGuid, NULL, (VOID **)&mPmicProtocol);
  if (EFI_ERROR (Status)) {
    mPmicProtocol = NULL;
    DEBUG ((EFI_D_ERROR, "Failed to Locate PMIC Protocol! Status = %r\n", Status));
  }

  // Configure the MT6833 SoC keypad matrix: 1 row x 2 columns, 32 ms debounce,
  // matching mainline evergo DT (KPD_SEL row/col masks).
  MmioWrite32 (EVERGO_KPD_BASE + EVERGO_KPD_DEBOUNCE, (32U << 5) & 0x3FFFU);
  {
    UINT32 Sel = MmioRead32 (EVERGO_KPD_BASE + EVERGO_KPD_SEL);
    Sel &= ~((0x3FU << 4) | (0x3FU << 10));
    Sel |= (0x10U) | (0xC00U);
    MmioWrite32 (EVERGO_KPD_BASE + EVERGO_KPD_SEL, Sel);
  }

  // Configure keys
  /// Volume Up Button (MT6359 PMIC HOME key)
  StaticContext       = KeypadKeyCodeToKeyContext (115);
  StaticContext->Type = KEY_TYPE_PMIC;
  StaticContext->Pin = 0;

  /// Volume Down Button (MT6833 SoC keypad matrix, row 0 col 1)
  StaticContext       = KeypadKeyCodeToKeyContext (116);
  StaticContext->Type = KEY_TYPE_KEYPAD;
  StaticContext->Pin = EVERGO_KPD_VOL_DOWN_BIT;

  /// Power Button (MT6359 PMIC PWRKEY)
  StaticContext       = KeypadKeyCodeToKeyContext (117);
  StaticContext->Type = KEY_TYPE_PMIC;
  StaticContext->Pin = 1;

  return RETURN_SUCCESS;
}

EFI_STATUS
EFIAPI
KeypadDeviceReset (KEYPAD_DEVICE_PROTOCOL *This)
{
  LibKeyInitializeKeyContext(&KeyContextVolumeUp.EfiKeyContext);
  KeyContextVolumeUp.EfiKeyContext.KeyData.Key.ScanCode   = SCAN_UP;

  LibKeyInitializeKeyContext(&KeyContextVolumeDown.EfiKeyContext);
  KeyContextVolumeDown.EfiKeyContext.KeyData.Key.ScanCode = SCAN_DOWN;

  LibKeyInitializeKeyContext(&KeyContextPower.EfiKeyContext);
  KeyContextPower.EfiKeyContext.KeyData.Key.UnicodeChar   = CHAR_CARRIAGE_RETURN;

  return EFI_SUCCESS;
}

EFI_STATUS
KeypadDeviceGetKeys (
  KEYPAD_DEVICE_PROTOCOL *This,
  KEYPAD_RETURN_API      *KeypadReturnApi,
  UINT64                  Delta)
{
  EFI_STATUS Status    = EFI_SUCCESS;

  for (UINTN Index = 0; Index < (sizeof(KeyList) / sizeof(KeyList[0])); Index++) {
    KEY_CONTEXT_PRIVATE *Context = KeyList[Index];
    BOOLEAN             IsPressed = FALSE;

    if (Context->Type == KEY_TYPE_PMIC) {
      if (mPmicProtocol == NULL) {
        continue;
      }
      if (Context->Pin == 0) {
        mPmicProtocol->HomeButtonPressed(&IsPressed);
      } else if (Context->Pin == 1) {
        mPmicProtocol->PowerButtonPressed(&IsPressed);
      } else {
        continue;
      }
    } else if (Context->Type == KEY_TYPE_GPIO) {
      if (mGpioProtocol == NULL) {
        continue;
      }
      Status = mGpioProtocol->GetState (Context->Pin, &IsPressed);
      if (EFI_ERROR (Status)) {
        continue;
      }

      IsPressed = !IsPressed;
    } else if (Context->Type == KEY_TYPE_KEYPAD) {
      UINT32 Value = MmioRead32 (EVERGO_KPD_BASE + EVERGO_KPD_MEM);

      if (Value == 0) {
        // Unclocked/disconnected controller reads all zero; treat as released.
        IsPressed = FALSE;
      } else {
        IsPressed = ((Value & (1U << Context->Pin)) == 0);
      }
    } else {
      continue;
    }

    LibKeyUpdateKeyStatus (&Context->EfiKeyContext, KeypadReturnApi, IsPressed, Delta);
  }

  return EFI_SUCCESS;
}