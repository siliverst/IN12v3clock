#include "STM8S003F3.h"
#include "ds3231.h"
#include "i2c.h"
#include "eeprom.h"

static uint8_t ds3231_read(uint8_t reg, uint8_t *buf, uint8_t n);
static void ds3231_write(uint8_t reg, uint8_t *buf, uint8_t n);

// seconds, minutes, hours: valid BCD, 24h (bit 7 of the seconds and minutes, bit 6 of the hours are 0)
static uint8_t timeOk(uint8_t *t)
{
	return (t[0] < 0x60) && ((t[0] & 0x0F) < 10) && (t[1] < 0x60) && ((t[1] & 0x0F) < 10) &&
	       (t[2] < 0x24) && ((t[2] & 0x0F) < 10);
}

/*
- the oscillator must run on battery (EOSC = 0, it is 0 after power on, but could be set by another firmware);
- if the oscillator was stopped (OSF, battery was empty or removed), the time is garbage: set 00:00:00;
- the clock works in 24h format only: if the RTC is in 12h mode (set by another firmware),
  convert the hours register to 24h;
- if the PC left the time in EEPROM (tools/settime.py), set it (seconds, minutes, hours in BCD) and clear the flag.
*/
void ds3231Init(void)
{
	uint8_t h, h12;
	uint8_t t[3];
	uint8_t cs[2];																			// control, status
	
	i2c_init();
	if (ds3231_read(CONTROL_ADDR, cs, sizeof(cs)) && ((cs[0] & DS3231_EOSC) || (cs[1] & DS3231_OSF))){
		if (cs[1] & DS3231_OSF){
			h = 0;
			ds3231_write_time(&h, &h, &h);
		}
		cs[0] &= ~DS3231_EOSC;
		cs[1] &= ~DS3231_OSF;
		ds3231_write(CONTROL_ADDR, cs, sizeof(cs));
	}
	if (ds3231_read(HOURS_ADDR, &h, 1) && (h & DS3231_12H)){
		h12 = h & 0x1F;																		// BCD 1..12
		if (h12 == 0x12) {h12 = 0;}
		if (h & DS3231_PM) {
			h12 += 0x12;
			if ((h12 & 0x0F) > 0x09) {h12 += 0x06;}					// BCD correction
		}
		ds3231_write(HOURS_ADDR, &h12, 1);
	}
	if (EEPROM_readByte(EE_SETTIME_ADDR) == EE_SETTIME_FLAG){
		t[0] = EEPROM_readByte(EE_SETTIME_ADDR + 1);								// seconds
		t[1] = EEPROM_readByte(EE_SETTIME_ADDR + 2);								// minutes
		t[2] = EEPROM_readByte(EE_SETTIME_ADDR + 3);								// hours
		if (timeOk(t)) {ds3231_write(SECONDS_ADDR, t, sizeof(t));}
		EEPROM_writeByte(EE_SETTIME_ADDR, 0);
	}
}

/*
time is in BCD, the values are not changed if the RTC does not answer or the read is broken:
a bit error on the software I2C would show a wrong digit for 50ms (the time is read every 50ms).
A new time is taken when it is valid and the same in two reads one after another (50ms later),
the first read at start (iface_init) at once.
*/
void ds3231_read_time(uint8_t *seconds, uint8_t *minutes, uint8_t *hours)
{
	static uint8_t last[3] = {0xFF, 0xFF, 0xFF};
	uint8_t t[3];
	uint8_t same;

	if (!ds3231_read(SECONDS_ADDR, t, sizeof(t))) {return;}
	same = ((t[0] == last[0]) && (t[1] == last[1]) && (t[2] == last[2])) || (last[0] == 0xFF);
	last[0] = t[0];
	last[1] = t[1];
	last[2] = t[2];
	if (same && timeOk(t)){
		*seconds = t[0];
		*minutes = t[1];
		*hours = t[2];
	}
}

void ds3231_write_time(uint8_t *seconds, uint8_t *minutes, uint8_t *hours)
{
	uint8_t t[3];

	t[0] = *seconds;
	t[1] = *minutes;
	t[2] = *hours;
	ds3231_write(SECONDS_ADDR, t, sizeof(t));
}

// start and send the address of the chip and of the register, return ACK
static uint8_t ds3231_select(uint8_t reg)
{
	if (!i2c_bus_free()) {return 0;}
	i2c_start();
	i2c_shift(DS3231_ADDRESS);
	if (i2c_ack(READ_ANSWER) != ACK) {return 0;}
	i2c_shift(reg);
	return (i2c_ack(READ_ANSWER) == ACK);
}

// return 1 if ok
static uint8_t ds3231_read(uint8_t reg, uint8_t *buf, uint8_t n)
{
	uint8_t res = 0;

	if (ds3231_select(reg)){
		i2c_start();
		i2c_shift(DS3231_ADDRESS | 0x01);
		if (i2c_ack(READ_ANSWER) == ACK){
			while (n--){
				*buf++ = i2c_shift(0xFF);
				i2c_ack(n ? SET_ACK : SET_NAK);
			}
			res = 1;
		}
	}
	i2c_stop();
	return res;
}

static void ds3231_write(uint8_t reg, uint8_t *buf, uint8_t n)
{
	if (ds3231_select(reg)){
		while (n--){
			i2c_shift(*buf++);
			if (i2c_ack(READ_ANSWER) != ACK) {break;}
		}
	}
	i2c_stop();
}
