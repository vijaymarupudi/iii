#include "hardware/watchdog.h"
#include "pico/bootrom.h"

#include "fs.h"
#include "repl.h"
#include "serial.h"
#include "vm.h"

//------------------------------------------------
//--- constants and state

#define LINE_BUFFER_SIZE 256
static char line_buf[LINE_BUFFER_SIZE + 1];
static uint32_t line_buf_pos = 0;

static uint32_t script_rx_pos = 0;
static char filename[256] = "init.lua";
static char buffer[LINE_BUFFER_SIZE + 1];
static lfs_file_t temp_file;

//--- other state
bool in_rx_script = false;

enum {
  REPL_CMD_CLEAN = 'C',
  REPL_CMD_INIT = 'I',
  REPL_CMD_RESET = 'R',
  REPL_CMD_START_DATA = 'S',
  REPL_CMD_END_FILENAME = 'F',
  REPL_CMD_END_WRITE = 'W',
  REPL_CMD_PRINT = 'P',
  REPL_CMD_GET_FILENAME = 'G',
  REPL_CMD_BOOTLOAD = 'B'
};

//------------------------------------------------
//---- static helper functions

static void reset_script_rx() {
  script_rx_pos = 0;
  in_rx_script = false;
}

//------------------------------------------------
//--- external functions

void repl_init() {
  // nothing to do
}

bool handle_command(char cmd) {
  switch (cmd) {
  case REPL_CMD_CLEAN:
    serial("-- re-init with no script\r\n");
    vm_deinit();
    vm_init(false);
    break;

  case REPL_CMD_INIT:
    serial("-- re-init\r\n");
    vm_deinit();
    vm_init(true);
    break;

  case REPL_CMD_BOOTLOAD:
    serial("-- launching bootloader...\r\n");
    rom_reset_usb_boot(0, 0);
    break;

  case REPL_CMD_RESET:
    serial("-- reset device...\r\n");
    watchdog_reboot(0, 0, 1000);
    break;

  case REPL_CMD_START_DATA:
    if(fs_file_open(&temp_file, ".tmp", LFS_O_CREAT | LFS_O_WRONLY) == 0) {
      in_rx_script = true;
      script_rx_pos = 0;
      serial("-- receiving data\r\n");
    } else {
      serial("-- fail: start data\r\n");
    }

    break;

  case REPL_CMD_END_FILENAME:
    if(in_rx_script) {
      fs_file_close(&temp_file);
      fs_remove(".tmp");
      if (script_rx_pos < 1) {
        serial("-- no data received\r\n");
      } else {
        // need to strip the \r\n
        buffer[script_rx_pos] = '\0';
        uint8_t i = (uint8_t)script_rx_pos;
        while (i > 0 &&
               (buffer[i - 1] == '\r' || buffer[i - 1] == '\n')) {
          i--;
          buffer[i] = '\0';
        }
        serial("-- set filename: %s\r\n", buffer);
        // test if filename is ok
        const int flags = LFS_O_CREAT | LFS_O_WRONLY;
        lfs_file_t file;
        if (fs_file_open(&file, buffer, flags) == 0) {
          fs_file_close(&file);
          if(fs_file_size(&file)==0) fs_remove(buffer);
          strcpy(filename, buffer);
        } else {
          serial("-- bad filename!\r\n");
        }
      }
      reset_script_rx();
    } else {
      serial("-- file name end without start\r\n");
    }
    break;

  case REPL_CMD_END_WRITE:
    if(in_rx_script) {
      serial("-- write file\r\n");
      fs_file_close(&temp_file);
      if (script_rx_pos < 1) {
        serial("-- no data received\r\n");
        fs_remove(".tmp");
      } else {
        // test compilation, write on success
        if (vm_test_file(".tmp")) {
          fs_remove(filename);
          fs_rename(".tmp", filename);
          serial("-- file written: %s\r\n", filename);
        } else {
          serial("-- compilation fail!\r\n");
          fs_remove(".tmp");
        }
      }
      reset_script_rx();
    } else {
      serial("-- file write end without start");
    }
    break;

  case REPL_CMD_GET_FILENAME:
    serial("-- filename: %s\r\n", filename);
    break;

  // FIXME: this could be done line by line instad of full buffer
  case REPL_CMD_PRINT:
    lfs_file_t rfile;
    if (fs_file_open(&rfile, filename, LFS_O_RDONLY) == 0) {
      const unsigned int sz = (unsigned int)fs_file_size(&rfile);
      if (sz > 0) {
        char *buf = malloc(sz + 1);
        if (buf == NULL) {
          serial("malloc fail!\r\n");
          break;
        }
        buf[sz] = 0;
        fs_file_read(&rfile, buf, sz);
        serial(buf);
        free(buf);
      } else {
        serial("-- empty file\r\n");
      }
      fs_file_close(&rfile);
    } else {
      serial("-- no file\r\n");
    }
    break;

  default:
    serial("-- unknown command\r\n");
    return false;
  }
  return true;
}

void repl_handle_byte(uint8_t b) {
  if (b == '\n' || b == '\r') {
    // if (b == '\n') {
    if (line_buf[0] == '^' && line_buf[1] == '^') {
      char c = line_buf[2];
      if (c >= 97 && c <= 122) {
        // convert lowercase to uppercase ascii
        c -= 32;
      }
      if (!handle_command(c)) {
        serial("-- unknown command\r\n");
      }
      line_buf[2] = 0;
    } else {
      // not a command
      if (in_rx_script) {
        // add line to script buffer
        if (script_rx_pos + line_buf_pos < (LINE_BUFFER_SIZE)) {
          memcpy(buffer + script_rx_pos, line_buf, line_buf_pos);
          buffer[script_rx_pos + line_buf_pos] = '\n';
          script_rx_pos += line_buf_pos + 1;
        }
        fs_file_write(&temp_file, line_buf, line_buf_pos);
        fs_file_write(&temp_file, "\n", 1);
      } else {
        // compile and execute the line as lua source, printing any errors
        line_buf[line_buf_pos] = '\0';
        vm_run_buffer(line_buf);
      }
    }
    line_buf_pos = 0;
    // ECHO
    // printf("\r\n");
    return;
  }

  // ECHO
  // non-line-ending characters
  //serial("%c", b);
  if (line_buf_pos < LINE_BUFFER_SIZE) {
    line_buf[line_buf_pos++] = b;
  } else {
    // good chance we're getting sent serialosc gibberish?
    // so let's abandon it
    // serial("-- line buffer full!\r\n");
    line_buf_pos = 0;
  }
}

void repl_handle_bytes(uint8_t *data, uint32_t len) {
  if (len < 1)
    return;

  for (unsigned int i = 0; i < len; i++) {
    repl_handle_byte(data[i]);
  }
}
