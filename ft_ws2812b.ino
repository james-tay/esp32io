/*
   REFERENCES

     - https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/peripherals/rmt.html

   OVERVIEW

   In order to control a WS2812B addressable LED strip, we use the ESP32's
   built-in RMT API which uses hardware to clock out the timing pulses for
   pixel data. In general, an ESP32 (classic) has,
     - 512 RMT hardware symbols
     - thus, 10x LEDs = 240 symbols
     - thus, 21x LEDs = 504 symbols
   
   (Side note) It is possible to control more LEDs by having the RMT driver to
   use interrupts to refill the hardware memory as transmission progresses.

   Recall that a WS2812B LED strip expects 24-bits per LED. All bits for all
   LEDs are transmitted as a continuous stream of bits. After the bits for the
   last LED have been sent, the data line must be held LOW for 50usecs. In the
   datasheet, each bit is transmitted in 1.25 usecs, thus

     logic 0 = high for 0.4 usec, low for 0.85 usec
     logic 1 = high for 0.8 usec, low for 0.45 usec

   When using the RMT API, Working backwards, we transmit a complete line of
   data to all LEDs using,

     rmt_transmit(tx_chan, bytes_encoder, payload, size, transmit_config) ;

   The arguments above are,

     - "tx_chan", a "rmt_channel_handle_t" (an opaque pointer)
       - initialized by "rmt_new_tx_channel()", which takes in
       - "rmt_tx_channel_config_t" structure which defines our main properties

     - "bytes_encoder", a "rmt_encoder_handle_t" (an opaque pointer)
       - initialized by "rmt_new_bytes_encoder()", which takes in
       - "rmt_bytes_encoder_config_t" structure which defines 0-bit and 1-bit

     - "payload", unsigned char array of RGB for all LEDs (ie, num * 3)
     - "size", number of bytes in "payload"
     - "transmit_config", pointer to "rmt_transmit_config_t"

   Thus, the workflow is,

     rmt_new_tx_channel(&tx_config, &tx_chan) ;
     rmt_new_bytes_encoder(&encoder_config, &bytes_encoder) ;
     rmt_enable(tx_chan) ;
     while (main_loop)
     {
       ...
       rmt_transmit(tx_chan, bytes_encoder, led_data, size, &transmit_config) ;
       rmt_tx_wait_all_done(tx_chan, -1) ;
       delay(1) ; // 1 millisec for a reset, actual minimum is 50usec
     }
     rmt_disable(tx_chan) ;
     rmt_del_encoder(bytes_encoder) ;
     rmt_del_channel(tx_chan) ;

   IMPLEMENTATION

   In order to control a WS2812B LED strip, the user starts the "ft_ws2812b()"
   thread, specifying the GPIO pin and the number of LEDs on the strip.

     ft_ws2812b:<c>,<gpio_pin>,<LEDs>

   Next, the following interactive command can be used to manage the LEDs.
   Each call results in the "ft_ws2812b()" thread aborting its current work
   and adopting the new work.

     ws2812b <gpio_pin> <loops> [pattern_source]

   the "gpio_pin" is used to identify the "ft_ws2812b()" thread managing this
   RMT instance. "loops" determines the number of times "pattern_source" is
   played. If "loops" is "0", the "ft_ws2812b()" thread immediately returns
   to an idle state (the "pattern_source" argument is ignored). If "loops" is
   set to "-1", then "pattern_source" is repeated infinitely.

   The "pattern_source" file contains lines describing the RGB values for the
   LED strip, and also delay timings (in millisecs) between transmissions.
   Thus it has the following format,

     <rrggbb>[,<rrggbb>...]
     delay_ms <msecs>
     ...

   The following example shows an LED strip with 3 LEDs. A single pixel, moves
   while cycling red/green/blue in 500ms intervals.

     ff0000,000000,000000
     delay_ms 500
     000000,00ff00,000000
     delay_ms 500
     000000,000000,0000ff
     delay_ms 500
*/

#define WS_IDLE_WAIT_MSEC 250   // main loop idle time

/* ------------------------------------------------------------------------- */

/*
   This function is called from "f_user_thread_lifecycle()". Our job is to
   manage an RMT instance for a given GPIO pin. This function does not normally
   return. Our job is to prepare RMT resources, then enter our main loop,
   keeping an eye on "self->state". Once we're commanded to terminate, we
   release our RMT resources, recall that once UTHREAD_WRAPUP is set, we have
   DEF_MAX_THREAD_WRAPUP_MSEC to clean up.
*/

void ft_ws2812b(S_UserThread *self)
{
  if (self->num_args != 2)
  {
    strncpy(self->status, "Incorrect arguments", BUF_LEN_UTHREAD_STATUS) ;
    self->state = UTHREAD_STOPPED ;
    return ;
  }

  int led_pin = atoi(self->in_args[0]) ;
  int num_leds = atoi(self->in_args[1]) ;

  // allocate RMT resources



  // main loop ... until we're told to wrap up

  snprintf(self->status, BUF_LEN_UTHREAD_STATUS, "%d LEDs on GPIO:%d",
           num_leds, led_pin) ;
  self->state = UTHREAD_RUNNING ;
  while (self->state == UTHREAD_RUNNING)
  {


    delay(WS_IDLE_WAIT_MSEC) ;
  }

  // release RMT resources




}
