/*
   REFERENCES

     - https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/peripherals/rmt.html

   OVERVIEW

   In order to control a WS2812B addressable LED strip, we use the ESP32's
   built-in RMT API which uses hardware to clock out the timing pulses for
   pixel data. In general,
     - ESP32 (classic),
       - 512 RMT hardware symbols (eg, 10x LEDs = 240 symbols)
       - 8x channels sharing the above symbols
     - ESP32-S3,
       - 384 RMT hardware symbols
       - 8x channels (4x dedicated TX, 4x dedicated RX)
   
   The "rmt_transmit()" is called once for each row of LEDs. If the number
   of bits is more than the number of hardware symbols allocated, the RMT
   driver streams the payload, thus we must call "rmt_tx_wait_all_done()"
   before updating the payload with new data.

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

     ws2812b <thread_name> <loops> [pattern_source]

   the "thread_name" is used to identify the "ft_ws2812b()" thread managing
   this RMT instance. "loops" determines the number of times "pattern_source"
   is played. If "loops" is "0", the "ft_ws2812b()" thread immediately returns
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

   Since the ft_ws2812b() thread must exit within DEF_MAX_THREAD_WRAPUP_MSEC,
   the maximum "delay_ms" allowed is set by WS_MAX_DELAY_MS. The user can
   still implement longer delays by specifying multiple "delay_ms" lines.
*/

#define WS_IDLE_WAIT_MSEC       250             // main loop default idle time
#define WS_MEM_SYMBOLS          4 * 24          // 4x 24-bit pixels
#define WS_MAX_LEDS             130             // max LEDs per strip
#define WS_PATTERN_LINE         7 * WS_MAX_LEDS // single line in pattern file
#define WS_PIXEL_PAYLOAD        3 * WS_MAX_LEDS // parsed pixel payload buffer
#define WS_MAX_DELAY_MS         1000            // delay in f_ws2812b_cycle()
#define WS_RESOLUTION_HZ        10000000        // 10MHz, 10 cycles = 1 usec

/*
   This structure holds everything a ft_ws2812b() thread instance needs. It
   is intended to be referenced by the thread's "self->malloc_buf".
*/

struct td_led_strip {
  int led_pin ;                         // GPIO pin connected to LED strip
  int num_leds ;                        // total LEDs on the strip
  int cur_offset ;                      // current pattern file offset
  int cur_loop ;                        // number of completed pattern runs

  // the following are set by "f_ws2812b()"

  int loops ;                           // number of time to loop "pattern"
  char pattern[DEF_MAX_FILENAME_LEN] ;  // pattern source filename
  unsigned char new_config ;            // 0=normal, 1=new config arrived

  // all the structures used by the RMT APIs

  esp_err_t err ;                       // generic return value
  rmt_tx_channel_config_t tx_cfg ;      // input to rmt_new_tx_channel()
  rmt_channel_handle_t tx_chan ;        // output from rmt_new_tx_channel()
  rmt_bytes_encoder_config_t en_cfg ;   // input to rmt_new_bytes_encoder()
  rmt_encoder_handle_t en_bytes ;       // output from rmt_new_bytes_encoder()
  rmt_transmit_config_t transmit_cfg ;  // used by rmt_transmit()

  // the following (large) buffers support a single line of LED pixesl

  char txt_line[WS_PATTERN_LINE] ;              // a line in pattern file
  unsigned char payload[WS_PIXEL_PAYLOAD] ;     // parsed pixel data
} ;
typedef struct td_led_strip S_td_led_strip ;

/* ------------------------------------------------------------------------- */

/*
   This function is called from "f_action()" by the worker thread "idx". Our
   job is to parse and process the "ws2812b" command, including printing the
   help message.
*/

void f_ws2812b_cmd(int idx)
{
  char *tokens[4], *thread_name=NULL, *pattern_source=NULL ;
  int found=0, slot, loops ;
  int count = f_parse(G_runtime->worker[idx].cmd, tokens, 4) ;
  S_td_led_strip *td=NULL ;

  if (count < 3)
  {
    strncpy(G_runtime->worker[idx].result_msg,
            "ws2812b <thread_name> <loops> [pattern_source]\r\n"
            "  thread_name    - the ft_ws2812b user thread name\r\n"
            "  loops          - pattern loops, -1=infinite 0=stop\r\n"
            "  pattern_source - file containing pattern pixel data\r\n",
            BUF_LEN_WORKER_RESULT) ;
    G_runtime->worker[idx].result_code = 400 ;
    return ;
  }

  thread_name = tokens[1] ;
  loops = atoi(tokens[2]) ;
  if (count == 4)
    pattern_source = tokens[3] ;

  // now scan through G_runtime->utask[] and look for the correct instance.

  for (slot=0 ; slot < DEF_MAX_USER_THREADS ; slot++)
    if ((G_runtime->utask[slot].state == UTHREAD_RUNNING) &&
        (G_runtime->utask[slot].ft_addr == ft_ws2812b) &&
        (strcmp(G_runtime->utask[slot].name, thread_name) == 0))
    {
      found = 1 ;
      td = (S_td_led_strip*) G_runtime->utask[slot].malloc_buf ;
      if (pattern_source != NULL)
        strcpy(td->pattern, pattern_source) ;
      td->loops = loops ;
      td->new_config = 1 ;

      G_runtime->worker[idx].result_code = 200 ;
      snprintf(G_runtime->worker[idx].result_msg, BUF_LEN_WORKER_RESULT,
               "Updated '%s' using GPIO%d.\r\n", thread_name, td->led_pin) ;
    }

  if (found == 0)
  {
    G_runtime->worker[idx].result_code = 400 ;
    snprintf(G_runtime->worker[idx].result_msg, BUF_LEN_WORKER_RESULT,
             "No ft_ws2812b thread named '%s'.\r\n", thread_name) ;
  }
}

/* ------------------------------------------------------------------------- */

/*
   This function is called from f_ws2812b_cycle(). Our job is to read one
   line from "td->pattern", starting at "td->cur_offset". The line is placed
   into "td->txt_line". Return the number of bytes read. If the file does
   not exist, we return -1 or 0 if there's no more to read.
*/

int f_ws2812b_readline(struct td_led_strip *td)
{
  File f = SPIFFS.open(td->pattern, "r") ;
  if ((!f) || (f.size() < 1))
    return(-1) ;                                // file is probably absent

  if (td->cur_offset >= f.size())               // already at/past EOF
  {
    f.close() ;
    return(0) ;
  }

  if (td->cur_offset > 0)
    f.seek(td->cur_offset) ;    // note, position is indexed from zero

  // note that readBytesUntil() returns number of bytes placed in the buffer,
  // excluding the terminator character. We don't know if we reached EOF.

  int amt = f.readBytesUntil('\n', td->txt_line, WS_PATTERN_LINE - 1) ;
  if (amt > 0)
    td->txt_line[amt] = 0 ;     // readBytesUntil() does not NULL terminate
  f.close() ;

  if (amt > 0)
    if (td->txt_line[amt-1] == '\r')
      td->txt_line[amt-1] = 0 ;
    return (amt + 1) ;          // bytes read including terminator character
  return(0) ;
}

/*
   This function is called from f_ws2812b_cycle(). Our job is to parse the
   RGB text in "td->txt_line", placing the result in "td->payload". In the
   process, the contents of "td->txt_line" are modified (by strtok_r). Recall
   that the WS2812B pixel format is "ggrrbb" while our input is "rrggbb". The
   total number of pixels parsed is returned.
*/

int f_ws2812b_parse(struct td_led_strip *td)
{
  int pixels=0 ;
  char *p=NULL, *token ;

  token = strtok_r(td->txt_line, ",", &p) ;
  while ((token) && (pixels < td->num_leds))
  {
    int offset = 3 * pixels ;
    unsigned long rgb = strtoul(token, NULL, 16) ;      // parse "rrggbb" hex
    td->payload[offset] = (rgb >> 8) & 0xFF ;           // green
    td->payload[offset+1] = (rgb >> 16) & 0xFF ;        // red
    td->payload[offset+2] = rgb & 0xFF ;                // blue

    pixels++ ;
    token = strtok_r(NULL, ",", &p) ;                   // move to next pixel
  }

  return(pixels) ;
}

/*
   This function is called from ft_ws2812b(). If we have no work to do, we
   return immediately. If we have work to do, this function will transmit data
   for 1x row of LEDs, update state and then return. The following illustrates
   what we do,

   - check the "new_config" flag, if "1", this means a user has given us a new
     pattern file and the number of loops to run through. Update our internal
     state if needed, set the flag back to "0".
   - if've been assigned work, check if we've reached our pattern loop limit.
     If we still have work to do,
     - Check where in the pattern file we were last at, read 1x line of pixel
       data.
     - Parse the line of pixel data (text) into RGB values, save it into
       the WS2812B's GRB format, and call "rmt_transmit()"

   If work was done, this function returns 1, which indicates we may still
   have more work to do, and should be called again soon. Returning 0 means
   we have no work to do and can idle for a bit.
*/

int f_ws2812b_cycle(struct td_led_strip *td)
{
  // start by checking "new_config", because it means life will be different.

  if (td->new_config)
  {
    td->cur_offset = 0 ;
    td->cur_loop = 0 ;
    td->new_config = 0 ;
  }

  // if "td->loops" is "0", or we've completed the requested number of loops,
  // then we have no work to do.

  if ((td->loops == 0) || (td->cur_loop == td->loops))
    return(0) ;

  // if "td->loops" is positive, check if we are actually done.

  if ((td->loops > 0) && (td->cur_loop == td->loops))
    return(0) ;

  // if we're here, then we have work to do, try read one line from "pattern".

  td->txt_line[0] = 0 ;
  int amt = f_ws2812b_readline(td) ;
  if (amt < 0)                                  // pattern file absent
  {
    td->loops = 0 ;
    td->cur_loop = 0 ;
    strcpy(td->pattern, "<absent>") ;
    return(0) ;
  }
  if ((amt == 0) || (strlen(td->txt_line) < 1)) // reached EOF, loop complete.
  {
    td->cur_loop++ ;
    td->cur_offset = 0 ;
    return(0) ;
  }
  else                                          // move forward file position
    td->cur_offset = td->cur_offset + amt ;

  // see what to do with "td->txt_line", is pixel data or a command ?

  if (strncmp(td->txt_line, "delay_ms", 8) == 0)
  {
    int nap_ms = strtol(td->txt_line + 8, NULL, 10) ;
    if (nap_ms > 0)
    {
      if (nap_ms > WS_MAX_DELAY_MS)
        nap_ms = WS_MAX_DELAY_MS ;
      delay(nap_ms) ;
    }
  }
  else
  {
    int parsed = f_ws2812b_parse(td) ;
    if (parsed == td->num_leds)
    {
      rmt_transmit(td->tx_chan, td->en_bytes, td->payload, parsed * 3,
                   &td->transmit_cfg) ;
      rmt_tx_wait_all_done(td->tx_chan, -1) ;
      delay(1) ;                        // mandatory pause to reset the WS2812B
    }
  }
  return(1) ;
}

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

  // allocate thread data structures, free()'ed in f_task_stop().

  self->malloc_buf = malloc(sizeof(S_td_led_strip)) ;
  if (self->malloc_buf == NULL)
  {
    strncpy(self->status, "malloc failed", BUF_LEN_UTHREAD_STATUS) ;
    self->state = UTHREAD_STOPPED ;
    return ;
  }
  memset(self->malloc_buf, 0, sizeof(S_td_led_strip)) ;
  S_td_led_strip *td = (S_td_led_strip*) self->malloc_buf ;
  td->led_pin = atoi(self->in_args[0]) ;
  td->num_leds = atoi(self->in_args[1]) ;
  strcpy(td->pattern, "<none>") ;

  // allocate RMT resources

  td->tx_cfg.clk_src = RMT_CLK_SRC_DEFAULT ;
  td->tx_cfg.gpio_num = (gpio_num_t) td->led_pin ;
  td->tx_cfg.resolution_hz = WS_RESOLUTION_HZ ;
  td->tx_cfg.mem_block_symbols = WS_MEM_SYMBOLS ;
  td->tx_cfg.trans_queue_depth = 1 ;
  td->tx_cfg.flags.invert_out = false ;
  td->err = rmt_new_tx_channel(&td->tx_cfg, &td->tx_chan) ;
  if (td->err != ESP_OK)
  {
    strncpy(self->status, "rmt_new_tx_channel() failed",
            BUF_LEN_UTHREAD_STATUS) ;
    self->state = UTHREAD_STOPPED ;
    return ;
  }

  // this is the byte encoder config which sets pulse timings for the WS2812B.

  td->en_cfg.bit0.level0 = 1 ;
  td->en_cfg.bit0.duration0 = 3 ;       // ie, 0.3 usec
  td->en_cfg.bit0.level1 = 0 ;
  td->en_cfg.bit0.duration1 = 9 ;       // ie, 0.9 usec
  td->en_cfg.bit1.level0 = 1 ;
  td->en_cfg.bit1.duration0 = 9 ;       // ie, 0.9 usec
  td->en_cfg.bit1.level1 = 0 ;
  td->en_cfg.bit1.duration1 = 3 ;       // ie, 0.3 usec
  td->en_cfg.flags.msb_first = 1 ;
  td->err = rmt_new_bytes_encoder(&td->en_cfg, &td->en_bytes) ;
  if (td->err != ESP_OK)
  {
    strncpy(self->status, "rmt_new_bytes_encoder() failed",
            BUF_LEN_UTHREAD_STATUS) ;
    rmt_del_channel(td->tx_chan) ;
    self->state = UTHREAD_STOPPED ;
    return ;
  }

  td->err = rmt_enable(td->tx_chan) ;
  if (td->err != ESP_OK)
  {
    strncpy(self->status, "rmt_enable() failed", BUF_LEN_UTHREAD_STATUS) ;
    rmt_del_encoder(td->en_bytes) ;
    rmt_del_channel(td->tx_chan) ;
    self->state = UTHREAD_STOPPED ;
    return ;
  }

  td->transmit_cfg.loop_count = 0 ;
  td->transmit_cfg.flags.eot_level = 0 ;

  // main loop ... until we're told to wrap up

  self->state = UTHREAD_RUNNING ;
  while (self->state == UTHREAD_RUNNING)
  {
    int activity = f_ws2812b_cycle(td) ;
    if (activity == 0)
    {
      snprintf(self->status, BUF_LEN_UTHREAD_STATUS,
               "%d LEDs on GPIO:%d loop:%d/%d pattern:%s",
               td->num_leds, td->led_pin, td->cur_loop, td->loops,
               td->pattern) ;

      if (td->loops != -1)              // no pause if set for infinite loops
        delay(WS_IDLE_WAIT_MSEC) ;
    }
  }

  // release RMT resources

  rmt_disable(td->tx_chan) ;
  rmt_del_encoder(td->en_bytes) ;
  rmt_del_channel(td->tx_chan) ;
  self->state = UTHREAD_STOPPED ;
}
