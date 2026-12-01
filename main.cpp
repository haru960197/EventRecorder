#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

// Metavision HAL headers
#include <metavision/hal/device/device.h>
#include <metavision/hal/device/device_discovery.h>
#include <metavision/hal/facilities/i_events_stream.h>
#include <metavision/hal/facilities/i_geometry.h>
#include <metavision/hal/utils/device_config.h>

#ifdef __linux__
#include <termios.h>
#include <unistd.h>
#endif

namespace {

volatile std::sig_atomic_t g_interrupted = 0;

void handle_signal(int /*sig*/)
{
  g_interrupted = 1;
}

void setup_signal_handlers()
{
#ifdef __linux__
  struct sigaction sa
  {
  };
  sa.sa_handler = handle_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0; // Do not set SA_RESTART so getline() returns on SIGINT/SIGTERM
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
#else
  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);
#endif
}

std::string trim_whitespace(const std::string &str)
{
  const auto first = std::find_if_not(str.begin(), str.end(), [](unsigned char ch) {
    return std::isspace(ch) != 0;
  });
  if (first == str.end())
  {
    return "";
  }
  const auto last = std::find_if_not(str.rbegin(), str.rend(), [](unsigned char ch) {
    return std::isspace(ch) != 0;
  }).base();
  return std::string(first, last);
}

bool is_all_ascii_digits(const std::string &str)
{
  if (str.empty())
  {
    return false;
  }
  return std::all_of(str.begin(), str.end(), [](unsigned char ch) {
    return std::isdigit(ch) != 0;
  });
}

/// Scan output_dir for existing numeric .raw files and return the next NNN.raw path.
std::filesystem::path get_next_raw_path(const std::filesystem::path &output_dir)
{
  long long max_index = -1;
  std::error_code ec;

  for (const auto &entry : std::filesystem::directory_iterator(output_dir, ec))
  {
    if (ec)
    {
      break;
    }
    if (!entry.is_regular_file(ec))
    {
      continue;
    }

    const std::filesystem::path p = entry.path();
    if (p.extension() != ".raw")
    {
      continue;
    }

    const std::string stem = p.stem().string();
    if (!is_all_ascii_digits(stem))
    {
      continue;
    }

    try
    {
      const long long value = std::stoll(stem);
      if (value > max_index)
      {
        max_index = value;
      }
    }
    catch (const std::exception &)
    {
      // Ignore filenames whose numeric value overflows long long
    }
  }

  const long long next_index = max_index + 1;
  std::ostringstream oss;
  oss << std::setw(3) << std::setfill('0') << next_index << ".raw";
  return (output_dir / oss.str()).lexically_normal();
}

void flush_stdin_if_tty()
{
#ifdef __linux__
  if (isatty(STDIN_FILENO))
  {
    tcflush(STDIN_FILENO, TCIFLUSH);
  }
#endif
}

void print_usage(const char *prog)
{
  std::cout << "Usage: " << prog << " [OPTIONS]\n"
            << "\n"
            << "Interactive continuous RAW event recorder.\n"
            << "Keeps the camera open and saves sequentially numbered files (000.raw, 001.raw, ...).\n"
            << "\n"
            << "Options:\n"
            << "  -t, --time <seconds>     Recording duration per capture in seconds (default: 3.0)\n"
            << "  -d, --dir <directory>    Output directory for .raw files (default: .)\n"
            << "  -h, --help               Show this help message\n"
            << "\n"
            << "Controls while running:\n"
            << "  Enter                    Start recording the next numbered .raw file\n"
            << "  q + Enter / Ctrl+C       Stop camera and exit\n"
            << std::endl;
}

} // namespace

int main(int argc, char *argv[])
{
  float recording_duration = 3.0f;
  std::filesystem::path output_dir = ".";

  // ---- Parse command-line arguments ----
  for (int i = 1; i < argc; ++i)
  {
    if (std::strcmp(argv[i], "-t") == 0 || std::strcmp(argv[i], "--time") == 0)
    {
      if (i + 1 >= argc)
      {
        std::cerr << "Missing value for -t/--time option." << std::endl;
        return 1;
      }
      char *end_ptr = nullptr;
      recording_duration = std::strtof(argv[++i], &end_ptr);
      if (end_ptr == argv[i] || *end_ptr != '\0' || !std::isfinite(recording_duration) || recording_duration <= 0.0f)
      {
        std::cerr << "Invalid duration: '" << argv[i]
                  << "'. Please provide a positive number in seconds." << std::endl;
        return 1;
      }
    }
    else if (std::strcmp(argv[i], "-d") == 0 || std::strcmp(argv[i], "--dir") == 0)
    {
      if (i + 1 >= argc)
      {
        std::cerr << "Missing value for -d/--dir option." << std::endl;
        return 1;
      }
      output_dir = argv[++i];
    }
    else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0)
    {
      print_usage(argv[0]);
      return 0;
    }
    else if (argv[i][0] == '-')
    {
      std::cerr << "Unknown option: '" << argv[i] << "'. Use -h for help." << std::endl;
      return 1;
    }
    else
    {
      std::cerr << "Unexpected positional argument: '" << argv[i] << "'. Use -h for help." << std::endl;
      return 1;
    }
  }

  // ---- Prepare output directory ----
  std::error_code dir_ec;
  if (!std::filesystem::exists(output_dir, dir_ec))
  {
    if (dir_ec || !std::filesystem::create_directories(output_dir, dir_ec))
    {
      std::cerr << "[ERROR] Failed to create output directory: " << output_dir
                << (dir_ec ? " (" + dir_ec.message() + ")" : "") << std::endl;
      return 1;
    }
    std::cout << "[INFO] Created output directory: " << output_dir << std::endl;
  }
  else if (!std::filesystem::is_directory(output_dir, dir_ec))
  {
    std::cerr << "[ERROR] Output path exists and is not a directory: " << output_dir << std::endl;
    return 1;
  }

  setup_signal_handlers();

  // ---- Open device via Metavision HAL ----
  std::cout << "[INFO] Opening camera via Metavision HAL..." << std::endl;
  Metavision::DeviceConfig device_config;
  device_config.enable_biases_range_check_bypass(true);

  std::unique_ptr<Metavision::Device> device;
  try
  {
    device = Metavision::DeviceDiscovery::open("", device_config);
  }
  catch (const std::exception &e)
  {
    std::cerr << "[ERROR] Exception during device discovery: " << e.what() << std::endl;
    return 1;
  }

  if (!device)
  {
    std::cerr << "[ERROR] Failed to open camera via Metavision HAL." << std::endl;
    return 1;
  }
  std::cout << "[INFO] Camera successfully opened via HAL." << std::endl;

  auto *i_events_stream = device->get_facility<Metavision::I_EventsStream>();
  auto *i_geometry = device->get_facility<Metavision::I_Geometry>();

  if (!i_events_stream)
  {
    std::cerr << "[ERROR] I_EventsStream facility not available." << std::endl;
    return 1;
  }

  const int sensor_width = i_geometry ? i_geometry->get_width() : 320;
  const int sensor_height = i_geometry ? i_geometry->get_height() : 320;
  std::cout << "[INFO] Sensor geometry: " << sensor_width << " x " << sensor_height << std::endl;
  std::cout << "[INFO] Output directory: " << output_dir << std::endl;
  std::cout << "[INFO] Duration per capture: " << recording_duration << "s" << std::endl;

  // ---- Start event stream and background buffer consumer ----
  i_events_stream->start();

  std::atomic<bool> stop_stream{false};
  std::atomic<bool> stream_error{false};

  std::thread stream_thread([&]() {
    while (!stop_stream.load())
    {
      const short status = i_events_stream->poll_buffer();
      if (status < 0)
      {
        std::cerr << "\n[WARN] Event stream ended unexpectedly (poll returned " << status << ")." << std::endl;
        stream_error.store(true);
        break;
      }
      if (status > 0)
      {
        // Drain buffers continuously; when log_raw_data() is active, this writes to the RAW file.
        i_events_stream->get_latest_raw_data();
      }
      else
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  });

  // ---- Interactive continuous recording loop ----
  size_t recorded_count = 0;
  const auto target_duration = std::chrono::duration<float>(recording_duration);

  while (!g_interrupted && !stream_error.load())
  {
    const std::filesystem::path preview_path = get_next_raw_path(output_dir);
    flush_stdin_if_tty();

    std::cout << "\n[READY] Next: " << preview_path.string()
              << " | Press Enter to record (" << recording_duration
              << "s), 'q' + Enter to quit: " << std::flush;

    std::string line;
    if (!std::getline(std::cin, line))
    {
      if (g_interrupted)
      {
        std::cout << "\n[INFO] Interrupted." << std::endl;
      }
      else
      {
        std::cout << "\n[INFO] Input stream closed. Exiting." << std::endl;
      }
      break;
    }

    if (g_interrupted || stream_error.load())
    {
      break;
    }

    const std::string cmd = trim_whitespace(line);
    if (cmd == "q" || cmd == "Q")
    {
      break;
    }
    if (!cmd.empty())
    {
      std::cout << "[INFO] Unknown input '" << cmd << "'. Press Enter to record or 'q' + Enter to quit." << std::endl;
      continue;
    }

    // Re-scan right before recording to ensure no existing file is overwritten
    const std::filesystem::path output_path = get_next_raw_path(output_dir);
    if (!i_events_stream->log_raw_data(output_path.string()))
    {
      std::cerr << "[ERROR] Failed to open RAW output file: " << output_path << std::endl;
      continue;
    }

    std::cout << "[REC] Recording " << output_path.string() << " (" << recording_duration << "s)..." << std::endl;
    const auto rec_start = std::chrono::steady_clock::now();

    while (!g_interrupted && !stream_error.load())
    {
      const auto elapsed = std::chrono::steady_clock::now() - rec_start;
      if (elapsed >= target_duration)
      {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    i_events_stream->stop_log_raw_data();
    ++recorded_count;

    std::error_code size_ec;
    const auto file_size = std::filesystem::file_size(output_path, size_ec);
    if (!size_ec)
    {
      std::cout << "[DONE] Saved: " << output_path.string() << " (" << file_size << " bytes)" << std::endl;
    }
    else
    {
      std::cout << "[DONE] Saved: " << output_path.string() << std::endl;
    }

    if (g_interrupted)
    {
      std::cout << "[INFO] Interrupted during recording. Stopping..." << std::endl;
      break;
    }
  }

  // ---- Cleanup (stop thread before stopping stream) ----
  stop_stream.store(true);
  if (stream_thread.joinable())
  {
    stream_thread.join();
  }

  i_events_stream->stop_log_raw_data();
  i_events_stream->stop();

  std::cout << "[INFO] Exiting. Recorded " << recorded_count << " file(s)." << std::endl;
  return stream_error.load() ? 1 : 0;
}
