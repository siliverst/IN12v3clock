#include "STM8S003F3.h"
#include "hc595.h"
#include "display.h"
#include "rgb.h"
#include "macro.h"
#include "eeprom.h"
#include <string.h>

/*
Digits PWM: the 595 chain is reloaded up to 3 times per TIM2 period (10000 ticks, 100/200/400Hz, see displaySetPwm()):
by update with the "on" frame, by CC1 (at t1) and CC3 (at t2 >= t1) with the frames of the digits still on.
A digit has its on time: full bright digits - all the period, dim digits - dimLevel, others - bright0.
t1, t2 are the two on times of the normal and dim digits, CC3 is used only for the dim digits (flip fade effect).
Two banks of frames: main fills the back bank and switches "front" (one byte write, atomic),
so the ISR never shifts out a half updated frame.
*/
#define FRAME_SIZE		HC595_CHAIN
#define PERIOD				10000
static uint8_t	frames[2][3*FRAME_SIZE];					// [bank][on frame, frame after t1, frame after t2]
static volatile uint8_t front;										// bank used by ISR
static uint8_t	digits[NIXIE_COUNT];							// last shown digits, NIXIE_OFF - blank
static uint8_t	fullMask;													// digits at full brightness
static uint8_t	dimMask;													// digits with dimLevel brightness
static uint16_t	dimLevel;													// on time of the dim digits, timer ticks
static uint8_t	bright0;													// current digits brightness, %
static uint8_t	pwmDiv = 1;												// TIM2 periods in 10ms
static uint8_t	dotPulseCounter;
static uint8_t	dotSec;														// seconds 0..59: the slow modes are in step with the minute
volatile uint8_t flag10ms;

static void displayRender(void);

void displayInit ( void )
{
	// configure DOT_PIN as output
	sfr_PORTD.DDR.DDR6 = 1;     // input(=0) or output(=1)
	sfr_PORTD.CR1.C16  = 1;     // input: 0=float, 1=pull-up; output: 0=open-drain, 1=push-pull
	sfr_PORTD.CR2.C26  = 1;     // input: 0=no exint, 1=exint; output: 0=2MHz slope, 1=10MHz slope
	DOT_PIN = 0;
	
	// configure TIM2: 100Hz at start (1MHz, 10000 ticks), then displaySetPwm()
  sfr_TIM2.CR1.ARPE = 1;								// use buffered period register to avoid glitches
  sfr_TIM2.PSCR.PSC = 4;								// set TIM2 prescaler fTim = fcpu/2^pre with pre in [0..15], see displaySetPwm()
  sfr_TIM2.ARRH.byte = hibyte(10000);		// set reload period = (ARR+1)/fTim
  sfr_TIM2.ARRL.byte = lobyte(10000);
	sfr_TIM2.CCMR1.OC1PE 	= 1;						// buffer compare registers to avoid glitches when changing duty cycle:
	sfr_TIM2.CCMR2.OC2PE 	= 1;						// main writes them just after update, a new value below the counter is missed
	sfr_TIM2.CCMR3.OC3PE 	= 1;									// (CC3: the dim digits)
	sfr_TIM2.IER.UIE 			= 1;						// TIM2 update interrupt enable
	sfr_TIM2.CR1.CEN     	= 1;						// start TIM2
	
	hc595Init();
	hc595ChainShiftOut(frames[0]);	// all off
	memset(digits, NIXIE_OFF, sizeof(digits));
	displaySetBright(100);
	
	RGBinit();
}

/*
set bits of the digits from mask into the frame.
Bit of the chain: g = position*10 + digit, byte frame[4 - g/8], bit g%8 (see README, wiring).
*/
static void displayFill(uint8_t *frame, uint8_t mask)
{
	uint8_t pos, g;
	
	memset(frame, 0, FRAME_SIZE);
	for (pos = 0, g = 0; pos < NIXIE_COUNT; pos++, g += 10, mask >>= 1){
		if ((mask & 1) && (digits[pos] < 10)){
			frame[4 - ((g + digits[pos]) >> 3)] |= (uint8_t)(1 << ((g + digits[pos]) & 7));
		}
	}
}

/*
frames and compare values by the on times of the digits.
A compare at 0 or at the period end is not needed (nothing changes), it is disabled.
*/
static void displayRender(void)
{
	uint8_t *f = frames[front ^ 1];
	uint8_t d, b, mOn = 0, mT1 = 0, mT2 = 0;
	uint16_t l, t1, t2;
	
	t1 = t2 = (uint16_t)bright0 * 100;
	if (dimMask){
		if (dimLevel < t1) {t1 = dimLevel;}
		else {t2 = dimLevel;}
	}
	for (d = 0, b = 1; d < NIXIE_COUNT; d++, b <<= 1){
		l = (fullMask & b) ? PERIOD + 1 : (dimMask & b) ? dimLevel : (uint16_t)bright0 * 100;
		if (l) {mOn |= b;}
		if (l > t1) {mT1 |= b;}
		if (l > t2) {mT2 |= b;}
	}
	displayFill(f, mOn);
	displayFill(f + FRAME_SIZE, mT1);
	displayFill(f + 2*FRAME_SIZE, mT2);
	sfr_TIM2.CCR1H.byte = hibyte(t1);
	sfr_TIM2.CCR1L.byte = lobyte(t1);
	sfr_TIM2.CCR3H.byte = hibyte(t2);
	sfr_TIM2.CCR3L.byte = lobyte(t2);
	d = (t1 != 0) && (t1 < PERIOD);					// new CC1IE
	b = (t2 != t1) && (t2 < PERIOD);					// new CC3IE
	// a compare flag is set also when its interrupt is disabled: clear the stale one before enabling,
	// else the frame is shifted out at once (byte write: rc_w0 flags, the others are not touched)
	l = 0;
	if (d && !sfr_TIM2.IER.CC1IE) {l |= 0x02;}
	if (b && !sfr_TIM2.IER.CC3IE) {l |= 0x08;}
	if (l) {sfr_TIM2.SR1.byte = (uint8_t)~l;}
	sfr_TIM2.IER.CC1IE = d;
	sfr_TIM2.IER.CC3IE = b;
	front ^= 1;
}

/*
digits PWM: 0 - 100Hz, 1 - 200Hz, 2 - 400Hz. Only the timer clock is changed (1, 2, 4MHz), the period is
10000 ticks always, so all the compare values stay the same. The prescaler is buffered: applied at the update.
*/
void displaySetPwm(uint8_t f)
{
	sfr_TIM2.PSCR.PSC = 4 - f;
	pwmDiv = (uint8_t)(1 << f);
}

// bright -> 0-100%
void displaySetBright(uint8_t bright)
{
	bright0 = bright;
	displayRender();
}

uint8_t displayGetBright(void)
{
	return bright0;
}

// digits from mask are shown with the on time level, timer ticks (0..10000), mask 0 - off
void displayDim(uint8_t mask, uint16_t level)
{
	dimMask = mask;
	dimLevel = level;
	displayRender();
}

/*
data[4] -> {minutes, tens of minutes, hours, tens of hours}, NIXIE_OFF - blank
full_bright_bitmask -> digits shown at 100% (also at the brightness 0)
*/
void displayNixie(uint8_t *data, uint8_t full_bright_bitmask)
{
	memcpy(digits, data, sizeof(digits));
	fullMask = full_bright_bitmask;
	displayRender();
}

/*
level -> 0..10000 (0.01% steps) of the current digits brightness.
The dot is on at the end of the period: switched on by CC2, off by the update ISR before the 595 shifting,
so even a short pulse is exact (it was switched on by the update ISR, and a compare inside the ~50us of
the shifting was handled after it: the short pulses were all the same, the low part of a ramp jerked).
*/
static void displayDotLevel (uint16_t level)
{
	uint16_t c = (level / 100) * bright0 + (level % 100) * bright0 / 100;	// pulse, timer ticks
	
	if (c == 0) {
		sfr_TIM2.IER.CC2IE 		= 0;						// TIM2 channel 2 compare interrupt disable
		DOT_PIN = 0;
	}else {
		c = PERIOD - c;
		sfr_TIM2.CCR2H.byte = hibyte(c);		// set PWM channel 2 duty period
		sfr_TIM2.CCR2L.byte = lobyte(c);
		if (!sfr_TIM2.IER.CC2IE){
			// CC2IF is set by every compare also when disabled: a stale flag would switch the dot on at once,
			// for the rest of the period. Byte write: rc_w0 flags, the others are not touched
			sfr_TIM2.SR1.byte = (uint8_t)~0x04;
		}
		sfr_TIM2.IER.CC2IE 		= 1;					// TIM2 channel 2 compare interrupt enable
	}
}

// bright -> 0-100% of the current digits brightness
void displayDot (uint8_t bright)
{
	displayDotLevel((uint16_t)bright * 100);
}

/*
An EEPROM write stalls the CPU (and the ISRs) for up to 6ms, the 595 chain keeps its state meanwhile,
so the stall lengthens the current PWM phase. Wait for the start of the longer phase:
the "off" phase at low brightness, the "on" phase at high brightness (else digits flash or dim).
*/
void displayWaitLongPhase(void)
{
	uint8_t t = (bright0 < 50) ? sfr_TIM2.CCR1H.byte : 0;	// phase start, 256 ticks units
	
	if (sfr_TIM2.CR1.CEN){																// timer is not running yet at start
		while ((uint8_t)(sfr_TIM2.CNTRH.byte - t - 1) > 1);	// 256..767 ticks after the phase start (ISR is done)
	}
}

// at a new second, sec - the seconds 0..59
void displayDotPulse (uint8_t sec)
{
	dotPulseCounter = 0;
	dotSec = sec;
}

// every 10ms in the time display, works 1s after displayDotPulse() only
void displayDotPulseProc (void)
{
	uint8_t c = dotPulseCounter;
	uint8_t n, sec;
	uint16_t p, seg;
	
	if (c < 100) {
		switch (e.colonBlinkingType) {
			case 0:																		// 0.5s pulse every second
				if (c < 50) {displayDot((c < 25 ? c : 49 - c) * 4);}
				break;
			case 1:
				displayDot(100);
				break;
			case 3:																		// 2s: 0.5s lights up, 0.5s on, 0.5s goes out, 0.5s off
			case 6:																		// the same, 6s: 1.5s steps
			case 7:																		// the same, 10s: 2.5s steps
				n = (e.colonBlinkingType == 3) ? 1 : (e.colonBlinkingType == 6) ? 3 : 5;	// seconds in a half cycle
				// the second in the cycle (60s is a multiple of it). Not "dotSec % (2*n)": SDCC 4.5 lost dotSec there
				// (--max-allocs-per-node 100000) and divided 2*n by itself, the cycle started again every second
				for (sec = dotSec; sec >= 2*n; sec -= 2*n) {}
				p = (uint16_t)sec * 100 + c;						// 10ms ticks from the cycle start
				seg = 50 * n;														// ticks in a step
				c = (uint8_t)((p % seg + 1) * 100 / seg);	// ramp up to 100
				switch (p / seg){
					case 1: c = 100; break;
					case 2: c = 100 - c; break;
					case 3: c = 0; break;
				}
				displayDotLevel((uint16_t)c * c);			// square: the eye sees the low part of the ramp better
				break;
			case 4:																		// 0.5s on, 0.5s off
				displayDot(c < 50 ? 100 : 0);
				break;
			case 5:																		// 1s on, 1s off
				displayDot((dotSec & 1) ? 0 : 100);
				break;
			default:
				displayDot(0);
				break;
		}
		dotPulseCounter++;
	}
}

/*
Clear the TIM2 flags by a byte write only (rc_w0: writing 1 does not change a flag). A bit clear (bres) reads SR1 and
writes it back: a flag set in between is lost. The dot CC2 is often a few ticks before the update, so the update was lost:
for a whole period the digits were off and the dot was on (seen at 400Hz on the slow pulses).
*/
#define TIM2_CLEAR(flags)		(sfr_TIM2.SR1.byte = (uint8_t)~(flags))

ISR_HANDLER (TIM2_UPD_ISR, _TIM2_OVR_UIF_VECTOR_)
{
	static uint8_t pwmCount;
	
	DOT_PIN = 0;
	// a short dot pulse: CC2 comes just before the update, but the update ISR has the higher priority and is run first.
	// The late CC2 would switch the dot on for the whole next period (a flash at the ends of the ramp, mostly at 400Hz):
	// drop it. Not at the almost full brightness: there CC2 is at the period start and belongs to this period
	if (sfr_TIM2.CCR2H.byte) {TIM2_CLEAR(0x04);}
	hc595ChainShiftOut(frames[front]);
	if (++pwmCount >= pwmDiv){
		pwmCount = 0;
		flag10ms = 1;
	}
	TIM2_CLEAR(0x01);		// UIF
  return;
} // TIM2_UPD_ISR


ISR_HANDLER (TIM2_CAP_ISR, _TIM2_CAPCOM_CC1IF_VECTOR_)
{
	//for digits (the flag is set also when the interrupt is disabled)
	if(sfr_TIM2.SR1.CC1IF){
		if (sfr_TIM2.IER.CC1IE){
			hc595ChainShiftOut(frames[front] + FRAME_SIZE);
		}
		TIM2_CLEAR(0x02);		// CC1IF
	}
	if(sfr_TIM2.SR1.CC3IF){
		if (sfr_TIM2.IER.CC3IE){
			hc595ChainShiftOut(frames[front] + 2*FRAME_SIZE);
		}
		TIM2_CLEAR(0x08);		// CC3IF
	}
	
	//for dot
	if(sfr_TIM2.SR1.CC2IF)
	{
		if (sfr_TIM2.IER.CC2IE){
			DOT_PIN = 1;
		}
		TIM2_CLEAR(0x04);		// CC2IF
	}
  return;
} // TIM2_CAP_ISR
