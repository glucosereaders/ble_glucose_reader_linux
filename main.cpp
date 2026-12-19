#include <iostream>
#include <chrono>
#include <cmath>
#include <dbus-cxx.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <ranges>
#include <sys/poll.h>

#include "dbus-cxx/standard-interfaces/objectmanagerproxy.h"

#include <argh.h>

using namespace std::chrono_literals;


namespace {
    constexpr auto GLUCOSE_SERVICE_UUID = "00001808-0000-1000-8000-00805f9b34fb";
    constexpr auto RECORD_ACCESS_CONTROL_POINT_CHARACTERISTIC_UUID = "00002a52-0000-1000-8000-00805f9b34fb";
    constexpr auto GLUCOSE_MEASUREMENT_CHARACTERISTIC_UUID = "00002a18-0000-1000-8000-00805f9b34fb";
    constexpr auto GLUCOSE_MEASUREMENT_CONTEXT_CHARACTERISTIC_UUID = "00002a34-0000-1000-8000-00805f9b34fb";

    using PropertyMap = std::map<std::string, DBus::Variant>;
    using InterfaceMap = std::map<std::string, PropertyMap>;
    using ManagedObjectsMap = std::map<DBus::Path, InterfaceMap>;
    using PropertiesChangedSignature = void(
        std::string,
        PropertyMap,
        std::vector<std::string>);

    struct GlucoseDevice {
        std::string address;
        std::string name;
        std::uint32_t class_of_device;
        std::uint16_t appearance;
        DBus::Path path;
        bool paired;
        bool connected;
        bool bonded;
        bool trusted;
        bool services_resolved;
        std::string address_type;
        bool discoverable;
        bool active;

        std::shared_ptr<DBus::ObjectProxy> op;

        std::shared_ptr<DBus::PropertyProxy<std::vector<uint8_t> > > adv_flags_pp;
        sigc::connection adv_flags_pp_conn;

        std::shared_ptr<DBus::PropertyProxy<int16_t> > rssi_pp;
        sigc::connection rssi_pp_conn;

        std::shared_ptr<DBus::PropertyProxy<bool> > connected_pp;
        sigc::connection connected_pp_conn;

        std::shared_ptr<DBus::PropertyProxy<bool> > services_resolved_pp;
        sigc::connection services_resolved_pp_conn;


        [[maybe_unused]] void print() const {
            std::cout << "Glucose Device:" << '\n';
            std::cout << "Address: " << address << "\n";
            std::cout << "Address Type: " << address_type << "\n";
            std::cout << "Name: " << name << "\n";
            std::cout << "Class of Device: " << class_of_device << "\n";
            std::cout << "Appearance: " << appearance << "\n";
            std::cout << "Path: " << path << "\n";
            std::cout << "Paired: " << paired << "\n";
            std::cout << "Connected: " << connected << "\n";
            std::cout << "Bonded: " << bonded << "\n";
            std::cout << "Trusted: " << trusted << "\n";
            std::cout << "Services Resolved: " << services_resolved << "\n";
            std::cout << "Discoverable: " << discoverable << "\n";
            std::cout << "Active: " << active << "\n";
        }
    };

    struct Characteristic {
        std::string uuid{};
        std::string path{};
        bool notify_acquired{};
        bool write_acquired{};
        bool notifying{};
        bool flag_notify{};
        bool flag_read{};
        bool flag_write{};
        bool flag_indicate{};

        [[maybe_unused]] void print() const {
            std::cout << "Characteristic:" << '\n';
            std::cout << "UUID: " << uuid << "\n";
            std::cout << "Path: " << path << "\n";
            std::cout << "Notify Acquired: " << notify_acquired << "\n";
            std::cout << "Write Acquired: " << write_acquired << "\n";
            std::cout << "Notifying: " << notifying << "\n";
            std::cout << "Flag Notify: " << flag_notify << "\n";
            std::cout << "Flag Read: " << flag_read << "\n";
            std::cout << "Flag Write: " << flag_write << "\n";
            std::cout << "Flag Indicate: " << flag_indicate << "\n";
        }
    };

    struct Measurement {
        std::chrono::year_month_day date{};
        std::chrono::hh_mm_ss<std::chrono::seconds> time;
        float value{};
        std::uint8_t meal_ctx{};
    };


    GlucoseDevice selected_device{};
    std::vector<GlucoseDevice> glucose_devices{};

    std::map<int, Measurement> measurements{};

    Characteristic racp_characteristic{};
    Characteristic glucose_measurement_characteristic{};
    Characteristic glucose_measurement_context_characteristic{};

    std::mutex devices_vector_mutex;
    std::mutex writing_mutex;
    std::mutex measurements_mutex;
    std::condition_variable writing_cv;
    bool racp_response_completed = false;
    bool racp_report_success = false;
    bool pairing_timed_out = false;

    std::mutex connect_mutex;
    std::condition_variable connect_cv;

    // Global DBUS objects
    std::shared_ptr<DBus::StandaloneDispatcher> dispatcher;
    std::shared_ptr<DBus::Connection> system_bus_connection;
    std::shared_ptr<DBus::ObjectProxy> bluez_root_op;
    std::shared_ptr<DBus::ObjectProxy> adapter_op;

    enum MeasurementUnit {
        MMOL_PER_L, // millimoles per liter
        MG_PER_DL // milligrams per deciliter
    };

    enum OutputFileFormat {
        CSV,
        JSON
    };

    MeasurementUnit output_measurement_unit = MMOL_PER_L;
    OutputFileFormat output_file_format = CSV;

    bool debug_messages = false;

    uint8_t scan_duration_secs = 5; // s
    uint16_t user_input_timeout_ms = 15000; // ms

    std::string provided_filename;


    std::string convert_meal_context_to_string(const uint8_t meal_context) {
        switch (meal_context) {
            case 1: return "\"Preprandial\"";
            case 2: return "\"Postprandial\"";
            case 3: return "\"Fasting\"";
            case 4: return "\"Casual\"";
            case 5: return "\"Bedtime\"";
            default: return "\"Unknown\"";
        }
    }


    void write_measurements_to_file() {
        std::string output_filename;

        if (!provided_filename.empty()) {
            output_filename = provided_filename;
        } else {
            auto now = std::chrono::system_clock::now();
            std::chrono::zoned_time local_time{std::chrono::current_zone(), now};

            std::string file_extension;
            switch (output_file_format) {
                case CSV:
                    file_extension = "csv";
                    break;
                case JSON:
                    file_extension = "json";
                    break;
                default:
                    file_extension = "csv";
            }
            output_filename = selected_device.name + std::format("_{:%Y%m%d_%H%M%S}.{}",
                                                                 std::chrono::floor<std::chrono::seconds>(
                                                                     local_time.get_local_time()), file_extension);
        }

        std::ofstream outFile(output_filename);

        if (!outFile.is_open()) {
            std::cerr << "Error: Could not open the file.\n";
            return;
        }

        if (output_file_format == JSON) {
            outFile << "[\n";
        }

        bool first = true;


        for (auto &[date, time, value, meal_ctx]: measurements | std::views::values) {
            if (!first) {
                if (output_file_format == JSON) {
                    outFile << ',';
                }
                outFile << '\n';
            }

            if (output_file_format == JSON) {
                outFile << "  [";
            }

            auto mvalue = value;

            if (output_measurement_unit == MG_PER_DL) {
                mvalue *= 18.016f;
            }

            outFile << std::format("\"{:%Y-%m-%d}", date) << " " << std::format("{:%H:%M:%S}\"", time) << ",";
            if (output_measurement_unit == MG_PER_DL) {
                outFile << static_cast<int>(std::lround(mvalue));
            } else {
                outFile << std::format("{:.1f}", mvalue);
            }

            if (meal_ctx != 0) {
                outFile << "," << convert_meal_context_to_string(meal_ctx);
            } else if (output_file_format == CSV) {
                outFile << ",";
            }

            if (output_file_format == JSON) {
                outFile << "]";
            }

            first = false;
        }

        if (output_file_format == JSON) {
            outFile << "\n]\n";
        } else if (!first) {
            outFile << '\n';
        }

        outFile.close();

        std::cout << "Wrote measurements to file: " << output_filename << "\n";
    }


    float convert_med_float_16(uint8_t lsb, uint8_t msb, const int add_to_exp) {
        // Combine little-endian octets (byte 0 = LSB, byte 1 = MSB)
        uint16_t raw = static_cast<uint16_t>(lsb) | (static_cast<uint16_t>(msb) << 8);

        // Handle IEEE 11073-20601 special values
        switch (raw) {
            case 0x07FE: // +INFINITY
                return std::numeric_limits<float>::infinity();
            case 0x0802: // -INFINITY
                return -std::numeric_limits<float>::infinity();
            case 0x07FF: // NaN (Not a Number)
            case 0x0800: // NRes (Not at this Resolution)
            case 0x0801: // Reserved for future use
                return std::numeric_limits<float>::quiet_NaN();
            default:
                break;
        }

        // Extract 4-bit signed exponent (bits 15..12) using two's complement
        auto exponent = static_cast<int8_t>((raw >> 12) & 0x0F);
        if (exponent >= 0x08) {
            exponent -= 0x10;
        }

        // Extract 12-bit signed mantissa (bits 11..0) using two's complement
        auto mantissa = static_cast<int16_t>(raw & 0x0FFF);
        if (mantissa >= 0x0800) {
            mantissa -= 0x1000;
        }

        // Calculate value: mantissa * 10^exponent
        return static_cast<float>(mantissa) * std::pow(10.0f, static_cast<float>(exponent + add_to_exp));
    }


    std::optional<std::tuple<std::uint16_t, Measurement> > get_measurement(const std::vector<uint8_t> &value) {
        if (value.empty())
            return std::nullopt;

        // Minimum size of value array
        size_t min_size = 10;

        // Check flags
        const auto flags = value[0];
        const bool time_offset_field_present = (flags & (1 << 0)) != 0;

        // Reassess minimum size of value array
        if (time_offset_field_present) {
            min_size += 2;
        }

        const bool glucose_concentration_and_type_sample_location_present = (flags & (1 << 1)) != 0;

        // Reassess minimum size of value array
        if (glucose_concentration_and_type_sample_location_present) {
            min_size += 3;
        }

        const bool glucose_concentration_in_units_of_mol_per_l = (flags & (1 << 2)) != 0;
        const bool sensor_status_annunciation_field_present = ((flags & (1 << 3)) != 0);
        const bool record_includes_context_information = ((flags & (1 << 4)) != 0);

        // Reassess minimum size of value array
        if (sensor_status_annunciation_field_present) {
            min_size += 2;
        }

        // Validate minimum size of value array
        if (value.size() < min_size)
            return std::nullopt;

        // Read sequence number
        auto seq_no = static_cast<std::uint16_t>(value[1] | (value[2] << 8));


        // Read base time
        const auto year = static_cast<std::uint16_t>(value[3] | (value[4] << 8));
        const auto month = static_cast<std::uint8_t>(value[5]);
        const auto day = static_cast<std::uint8_t>(value[6]);
        const auto hour = static_cast<std::uint8_t>(value[7]);
        const auto minute = static_cast<std::uint8_t>(value[8]);
        const auto second = static_cast<std::uint8_t>(value[9]);

        const auto ymd = std::chrono::year(year) / std::chrono::month(month) / std::chrono::day(day);

        if (!ymd.ok()) {
            std::cerr << "\nInvalid date\n";
            return std::nullopt;
        }

        const std::chrono::hh_mm_ss hms{
            std::chrono::hours(hour) + std::chrono::minutes(minute) + std::chrono::seconds(second)
        };

        // Read time offset, if exists
        auto time_offset = 0;
        if (time_offset_field_present) {
            time_offset = static_cast<std::int16_t>(value[10] | (value[11] << 8));
        }


        // Convert base time
        const auto tp = std::chrono::sys_days(ymd) + hms.to_duration() + std::chrono::minutes(time_offset);
        const auto dp = floor<std::chrono::days>(tp);
        const std::chrono::year_month_day new_ymd{dp};
        const std::chrono::hh_mm_ss new_tod{tp - dp};


        // Base units conversion - define exponent increment for internal unit representation to output unit
        auto inc_exp = 3; // convert from mol/L to mmol/L
        if (!glucose_concentration_in_units_of_mol_per_l) {
            inc_exp = 5; // convert from kg/L to mg/dl
        }

        // No point in returning if glucose concentration is not present
        if (!glucose_concentration_and_type_sample_location_present) {
            return std::nullopt;
        }

        // Read measured value, converting from medfloat16
        float measured_value = time_offset_field_present
                                   ? convert_med_float_16(value[12], value[13], inc_exp)
                                   : convert_med_float_16(value[10], value[11], inc_exp);

        if (!std::isfinite(measured_value)) {
            return std::nullopt;
        }

        // convert from mg/dL to mmol/L
        if (!glucose_concentration_in_units_of_mol_per_l) {
            measured_value /= 18.016f;
        }


        // Read type and sample location
        auto type_sample_location = time_offset_field_present ? value[14] : value[12];
        auto type = type_sample_location >> 4;
        auto sample_location = type_sample_location & 0x0F;

        // Read sensor status annunciation
        if (sensor_status_annunciation_field_present) {
            auto sensor_status_annunciation = time_offset_field_present
                                                  ? (value[15] | (value[16] << 8))
                                                  : (value[13] | (value[14] << 8));

            if (sensor_status_annunciation != 0) {
                if (debug_messages) {
                    std::cout << "Sensor status annunciation: " << sensor_status_annunciation << std::endl;
                }
                return std::nullopt;
            }


        }

        Measurement measurement{.date = new_ymd, .time = new_tod, .value = measured_value};

        return std::make_tuple(seq_no, measurement);
    }


    std::optional<GlucoseDevice> create_device_from_properties(
        const std::map<std::string, std::map<std::string, DBus::Variant> >::mapped_type &props,
        const bool active_device) {
        if (props.empty())
            return std::nullopt;

        auto device = GlucoseDevice{};

        if (props.contains("Address")) {
            device.address = props.at("Address").to_string();
        }

        if (props.contains("AddressType")) {
            device.address_type = props.at("AddressType").to_string();
        }

        if (props.contains("Name")) {
            device.name = props.at("Name").to_string();
        }

        if (props.contains("Connected")) {
            device.connected = props.at("Connected").to_bool();
        }

        if (props.contains("Appearance")) {
            device.appearance = props.at("Appearance").to_uint16();
        }

        if (props.contains("Class")) {
            device.class_of_device = props.at("Class").to_uint32();
        }

        if (props.contains("Bonded")) {
            device.bonded = props.at("Bonded").to_bool();
        }

        if (props.contains("Paired")) {
            device.paired = props.at("Paired").to_bool();
        }

        if (props.contains("Trusted")) {
            device.trusted = props.at("Trusted").to_bool();
        }

        if (props.contains("ServicesResolved")) {
            device.services_resolved = props.at("ServicesResolved").to_bool();
        }

        if (active_device) {
            device.active = active_device;
            if (props.contains("AdvertisingFlags")) {
                auto data = props.at("AdvertisingFlags");

                const auto vflags = data.to_vector<uint8_t>();
                if (!vflags.empty()) {
                    if (debug_messages) {
                        std::cout << " -> AdvertisingFlags: ";
                        for (const auto flag_char: vflags) {
                            std::cout << std::hex << std::setw(2) << std::setfill('0')
                                    << static_cast<unsigned int>(flag_char) << " ";
                        }
                        std::cout << std::dec << std::endl;
                    }

                    const auto flags = vflags[0];
                    const bool discoverable = flags & 0x01 || flags & 0x02;
                    device.discoverable = discoverable;
                }
            }
        }

        return device;
    }


    void print_help(const std::string &app_name) {
        std::cout << "Usage: " << app_name << " [OPTION]...\n\
Read measurements from glucose meter device \n\
\n\
  -h, --help                   display this help and exit\n\
  -d, --debug                  display debug messages\n\
  -u, --unit=UNIT              choose output measurement unit. UNIT types are [mmol] (for mmol per liter; default unit) or [mg] (mg per dL)\n\
  -s, --scan-duration=SECONDS  scan duration (in seconds). Default is 5 seconds.\n\
  -f, --filename=FILENAME      set output filename. Overrides automatic filename creation.\n\
  -o, --output=FORMAT          set output format. FORMAT types are [csv] (comma separated values; default output) or [json] (JavaScript Object Notation).\n\
\n";
    }


    int parse_options(const int argc, const char **argv) {
        argh::parser cmdl({
            "-u", "--unit", "-f", "--filename", "-s", "--scan-duration", "-o", "--output"
        });
        cmdl.parse(argc, argv);

        const std::filesystem::path fullPath = cmdl[0];
        const auto app_name = fullPath.filename().string();

        debug_messages = cmdl[{"d", "debug", "v", "verbose"}];

        if (debug_messages) {
            std::cout << "Debug mode is on\n";
        }

        if (cmdl[{"h", "help"}]) {
            print_help(app_name);
            return 0;
        }


        if (std::string provided_unit = cmdl({"u", "unit"}).str(); !provided_unit.empty()) {
            if (provided_unit == "mmol" || provided_unit == "MMOL") {
                if (debug_messages) {
                    std::cout << "Provided unit = mmol/L (EU)\n";
                }
                output_measurement_unit = MMOL_PER_L;
            } else if (provided_unit == "mg" || provided_unit == "MG") {
                if (debug_messages) {
                    std::cout << "Provided unit = mg/dL (US)\n";
                }
                output_measurement_unit = MG_PER_DL;
            } else {
                std::cerr << "Invalid value for unit: " << provided_unit << '\n';
                return -1;
            }
        }

        if (const auto scan_param = cmdl({"s", "scan-duration"})) {
            const std::string scan_str = scan_param.str();
            std::uint8_t duration = 0;
            const auto [ptr, ec] = std::from_chars(scan_str.data(), scan_str.data() + scan_str.size(), duration);

            // Rejects non-digits, trailing garbage, negative numbers, and values > 255 (or 0)
            if (ec != std::errc{} || ptr != scan_str.data() + scan_str.size() || duration == 0) {
                std::cerr << "Invalid value for scan duration (must be 1-255 seconds): " << scan_str << '\n';
                return -1;
            }

            scan_duration_secs = duration;
            if (debug_messages) {
                std::cout << "Scan duration: " << static_cast<int>(scan_duration_secs) << "s\n";
            }
        }

        if (std::string filename_str = cmdl({"f", "filename"}).str(); !filename_str.empty()) {
            provided_filename = filename_str;
        }

        if (std::string output_format = cmdl({"o", "output"}).str(); !output_format.empty()) {
            if (output_format == "csv" || output_format == "CSV") {
                if (debug_messages) {
                    std::cout << "Output format = CSV\n";
                }
                output_file_format = CSV;
            } else if (output_format == "json" || output_format == "JSON") {
                if (debug_messages) {
                    std::cout << "Output format = JSON\n";
                }
                output_file_format = JSON;
            } else {
                std::cerr << "Invalid value for output format: " << output_format << '\n';
                return -1;
            }
        }

        return 1;
    }


    void on_properties_adv_flags_changed_when_scanning(const std::vector<uint8_t> &new_flags,
                                                       const DBus::Path &path) {
        if (new_flags.empty()) {
            return;
        }

        if (debug_messages) {
            std::cout << "on_properties_adv_flags_changed_when_scanning: path = " << path << "\n";
            std::cout << "on_properties_adv_flags_changed_when_scanning: flags = " << std::hex << std::setw(2) <<
                    std::setfill('0')
                    << static_cast<unsigned int>(new_flags[0]) << std::dec << std::endl;
        }

        {
            std::scoped_lock lock(devices_vector_mutex);
            const auto it = std::ranges::find_if(glucose_devices,
                                                 [&](const GlucoseDevice &d) { return d.path == path; });

            if (it != glucose_devices.end()) {
                const bool discoverable = new_flags[0] & 0x01 || new_flags[0] & 0x02;
                it->discoverable = discoverable;
            }
        }
    }


    void on_properties_rssi_changed_when_scanning(const int16_t rssi, const DBus::Path &path) {
        if (debug_messages) {
            std::cout << "on_properties_rssi_changed_when_scanning: path = " << path << ", rssi = " << rssi << "\n";
        }

        {
            std::scoped_lock lock(devices_vector_mutex);
            const auto it = std::ranges::find_if(glucose_devices,
                                                 [&](const GlucoseDevice &d) { return d.path == path; });

            if (it != glucose_devices.end()) {
                it->active = true;
            }
        }
    }

    void on_connected_changed_when_connecting(const bool connected, const DBus::Path &path) {
        if (debug_messages) {
            std::cout << "on_properties_changed_when_connecting: path = " << path << "\n";
            std::cout << "on_properties_changed_when_connecting: connected = " << std::boolalpha << connected <<
                    std::noboolalpha << "\n";
        }

        if (selected_device.path == path) {
            {
                std::lock_guard lock(connect_mutex);
                selected_device.connected = connected;
            }
            connect_cv.notify_all();
        } else {
            if (debug_messages) {
                std::cout << "WTF" << '\n';
            }
        }
    }


    void on_services_resolved_changed_when_connecting(const bool resolved, const DBus::Path &path) {
        if (debug_messages) {
            std::cout << "on_services_resolved_changed_when_connecting: path = " << path << "\n";
            std::cout << "on_services_resolved_changed_when_connecting: resolved = " << std::boolalpha << resolved <<
                    std::noboolalpha << "\n";
        }

        if (selected_device.path == path) {
            {
                std::lock_guard lock(connect_mutex);
                selected_device.services_resolved = resolved;
            }
            connect_cv.notify_all();
        } else {
            if (debug_messages) {
                std::cout << "WTF" << '\n';
            }
        }
    }


    void on_properties_changed_when_pairing(const std::string &interface,
                                            PropertyMap changed_props,
                                            [[maybe_unused]] const std::vector<std::string> &invalidated_props,
                                            const DBus::Path &path) {
        if (debug_messages) {
            std::cout << "on_properties_changed_during_pairing: path = " << path << "\n";
        }
        for (const auto &key: std::views::keys(changed_props)) {
            if (debug_messages) {
                std::cout << "Key: " << key << '\n';
            }
        }

        if (interface == "org.bluez.Device1") {
            if (changed_props.contains("Paired")) {
                const bool paired = changed_props.at("Paired").to_bool();
                if (debug_messages) {
                    std::cout << "on_properties_changed_during_pairing() -> Device paired: " << std::boolalpha << paired
                            <<
                            std::noboolalpha << "\n";
                }
                selected_device.paired = paired;
            }

            if (changed_props.contains("Bonded")) {
                const bool bonded = changed_props.at("Bonded").to_bool();
                if (debug_messages) {
                    std::cout << "on_properties_changed_during_pairing() -> Device bonded: " << std::boolalpha << bonded
                            <<
                            std::noboolalpha << "\n";
                }
                selected_device.bonded = bonded;
            }

            if (changed_props.contains("Connected")) {
                const bool connected = changed_props.at("Connected").to_bool();
                if (debug_messages) {
                    std::cout << "on_properties_changed_during_pairing() -> Device Connected: " << std::boolalpha <<
                            connected
                            << std::noboolalpha << "\n";
                }
                selected_device.connected = connected;
            }

            if (changed_props.contains("ServicesResolved")) {
                const bool resolved = changed_props.at("ServicesResolved").to_bool();
                if (debug_messages) {
                    std::cout << "on_properties_changed_during_pairing() -> Services Resolved:" << std::boolalpha <<
                            resolved <<
                            std::noboolalpha << "\n";
                }
                selected_device.services_resolved = resolved;
            }
        }
    }


    void on_properties_changed_for_glucose_measurement(const std::string &interface,
                                                       PropertyMap changed_props,
                                                       [[maybe_unused]] const std::vector<std::string> &
                                                       invalidated_props,
                                                       [[maybe_unused]] const DBus::Path &sender_path) {
        if (interface == "org.bluez.GattCharacteristic1") {
            if (changed_props.contains("Notifying")) {
                if (debug_messages) {
                    std::cout << " -> Notifying: " << std::boolalpha << changed_props.at("Notifying").to_bool() <<
                            std::noboolalpha << "\n";
                }
            }
            if (changed_props.contains("Value")) {
                const std::vector<uint8_t> value = changed_props.at("Value").to_vector<uint8_t>();
                std::cout << "." << std::flush;

                const auto measurement = get_measurement(value);

                if (!measurement) {
                    return;
                }

                {
                    std::scoped_lock lock(measurements_mutex);

                    // Update if measurement entry exists for key
                    if (auto [key, mval] = *measurement; measurements.contains(key)) {
                        auto old_measurement = measurements[key];
                        old_measurement.date = mval.date;
                        old_measurement.time = mval.time;
                        old_measurement.value = mval.value;
                        measurements[key] = old_measurement;
                    } else {
                        measurements.insert({key, mval});
                    }
                }
            }
        }
    }


    void on_properties_changed_for_racp([[maybe_unused]] const std::string &interface,
                                        PropertyMap changed_props,
                                        [[maybe_unused]] const std::vector<std::string> &invalidated_props,
                                        [[maybe_unused]] const DBus::Path &sender_path) {
        if (debug_messages) {
            std::cout << "\non_properties_changed_for_racp():\n";
        }

        if (interface != "org.bluez.GattCharacteristic1") {
            if (debug_messages) {
                std::cout << " -> Unexpected interface: " << interface << "\n";
            }
            return;
        }

        if (changed_props.contains("Notifying")) {
            if (debug_messages) {
                std::cout << " -> Notifying: " << std::boolalpha << changed_props.at("Notifying").to_bool() <<
                        std::noboolalpha
                        << "\n";
            }
        }

        if (changed_props.contains("Value")) {
            const std::vector<uint8_t> value = changed_props.at("Value").to_vector<uint8_t>();

            if (debug_messages) {
                std::cout << " -> Value: ";

                for (const auto i: value) {
                    std::cout << std::hex << std::uppercase << std::setfill('0') << std::setw(2) << static_cast<int>(i)
                            <<
                            std::dec << " ";
                }

                std::cout << "\n";
            }

            {
                std::lock_guard lock(writing_mutex);

                if (value.size() != 4) {
                    std::cerr << "Invalid response size: " << value.size() << "\n";
                } else {
                    if (value[0] != 0x06 || value[1] != 0x00 || value[2] != 0x01) {
                        std::cerr << "Invalid response (unexpected op code): " << std::hex << std::uppercase <<
                                std::setfill('0') << std::setw(2) << static_cast<int>(value[0]) << std::dec << "\n";
                    } else {
                        if (value[3] == 0x01) {
                            if (debug_messages) {
                                std::cout << "RACP response success for Report All Records\n";
                            }
                            racp_report_success = true;
                        } else {
                            std::cerr << "RACP response failed for Report All Records\n";
                        }
                    }
                }

                racp_response_completed = true;
            }

            writing_cv.notify_one();
        }
    }

    void on_properties_changed_for_glucose_measurement_context([[maybe_unused]] const std::string &interface,
                                                               PropertyMap changed_props,
                                                               [[maybe_unused]] const std::vector<std::string> &
                                                               invalidated_props,
                                                               [[maybe_unused]] const DBus::Path &sender_path) {
        if (interface != "org.bluez.GattCharacteristic1") {
            if (debug_messages) {
                std::cout << " -> Unexpected interface: " << interface << "\n";
            }
            return;
        }

        if (changed_props.contains("Notifying")) {
            if (debug_messages) {
                std::cout << " -> Notifying: " << std::boolalpha << changed_props.at("Notifying").to_bool() <<
                        std::noboolalpha
                        << "\n";
            }
        }

        if (changed_props.contains("Value")) {
            const std::vector<uint8_t> value = changed_props.at("Value").to_vector<uint8_t>();

            if (value.empty()) {
                return;
            }

            size_t min_size = 3;

            const auto flags = value[0];
            const bool has_carbohydrate = (flags & (1 << 0)) != 0;
            const bool has_meal = (flags & (1 << 1)) != 0;
            const bool has_tester_health = (flags & (1 << 2)) != 0;
            const bool has_exercise = (flags & (1 << 3)) != 0;
            const bool has_medication = (flags & (1 << 4)) != 0;
            const bool has_hba1c = (flags & (1 << 6)) != 0;
            const bool has_extended_flags = (flags & (1 << 7)) != 0;

            if (has_carbohydrate) {
                min_size += 3;
            }

            if (has_meal) {
                min_size += 1;
            }

            if (has_tester_health) {
                min_size += 1;
            }

            if (has_exercise) {
                min_size += 3;
            }

            if (has_medication) {
                min_size += 3;
            }

            if (has_hba1c) {
                min_size += 2;
            }

            if (has_extended_flags) {
                min_size += 1;
            }

            if (value.size() < min_size) {
                std::cerr << "Invalid measurement context value size: " << value.size() << std::endl;
                return;
            }

            auto seq_no = static_cast<std::uint16_t>(value[1] | (value[2] << 8));

            if (has_meal) {
                auto meal_ctx_index = 3;

                if (has_extended_flags) {
                    meal_ctx_index += 1;
                }

                if (has_carbohydrate) {
                    meal_ctx_index += 3;
                }

                const auto ctx = value[meal_ctx_index];

                {
                    std::scoped_lock lock(measurements_mutex);

                    // Update if measurement entry exists for key
                    if (measurements.contains(seq_no)) {
                        auto old_measurement = measurements[seq_no];
                        old_measurement.meal_ctx = ctx;
                        measurements[seq_no] = old_measurement;
                    } else {
                        Measurement mval{.meal_ctx = ctx};
                        measurements.insert({seq_no, mval});
                    }
                }
            }
        }
    }


    void add_glucose_device(const DBus::Path &path, const InterfaceMap &interfaces, const bool active_device) {
        if (interfaces.contains("org.bluez.Device1")) {
            if (const auto &props = interfaces.at("org.bluez.Device1"); props.contains("UUIDs")) {
                for (DBus::Variant uuids = props.at("UUIDs"); const auto &uuid: uuids.to_vector<std::string>()) {
                    if (uuid == GLUCOSE_SERVICE_UUID) {
                        // check to see if the device is already discovered
                        bool not_found;
                        {
                            std::vector<GlucoseDevice>::iterator it;
                            std::scoped_lock lock(devices_vector_mutex);
                            it = std::ranges::find_if(glucose_devices,
                                                      [&](const GlucoseDevice &d) { return d.path == path; });
                            not_found = it == glucose_devices.end();
                        }

                        if (not_found) {
                            if (debug_messages) {
                                std::cout << "Registering new device: " << path << '\n';
                            }
                            auto device_result = create_device_from_properties(props, active_device);

                            if (!device_result) {
                                return;
                            }

                            auto device = device_result.value();

                            device.path = path;

                            // Add listener for updates to AdvertisingFlags
                            if (debug_messages) {
                                std::cout << "Adding PropertiesChanged listener for AdvertisingFlags" << '\n';
                            }
                            const auto device_op = system_bus_connection->create_object_proxy("org.bluez", path);
                            const auto adv_flags_pp = device_op->create_property<std::vector<uint8_t> >(
                                "org.bluez.Device1",
                                "AdvertisingFlags"
                            );
                            const auto adv_flags_connection = adv_flags_pp->signal_property_changed().connect(
                                sigc::bind(sigc::ptr_fun(&on_properties_adv_flags_changed_when_scanning), path));

                            device.op = device_op;
                            device.adv_flags_pp = adv_flags_pp;
                            device.adv_flags_pp_conn = adv_flags_connection;

                            // Add listener for updates to RSSI
                            if (debug_messages) {
                                std::cout << "Adding PropertiesChanged listener for RSSI" << '\n';
                            }
                            const auto rssi_pp = device.op->create_property<int16_t>(
                                "org.bluez.Device1",
                                "RSSI"
                            );
                            const auto rssi_connection = rssi_pp->signal_property_changed().connect(
                                sigc::bind(sigc::ptr_fun(&on_properties_rssi_changed_when_scanning), path));

                            device.rssi_pp = rssi_pp;
                            device.rssi_pp_conn = rssi_connection;

                            {
                                std::scoped_lock lock(devices_vector_mutex);
                                glucose_devices.push_back(device);
                            }
                        } else {
                            std::cerr << "Invalid state: Bug? Need to update device" << std::endl;
                        }
                    }
                }
            }
        }
    }


    void on_interfaces_added(const DBus::Path &path, const InterfaceMap &interfaces) {
        if (debug_messages) {
            std::cout << "on_interfaces_added: path = " << path << "\n";
        }
        add_glucose_device(path, interfaces, true);
    }


    std::uint32_t get_passkey() {
        std::cout << "Enter passkey (6 digits): " << std::flush;

        pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};

        // Wait up to 15000 ms (15 seconds) for input to be available

        if (const int ret = poll(&pfd, 1, user_input_timeout_ms); ret > 0 && pfd.revents & POLLIN) {
            if (std::string passkey; std::getline(std::cin, passkey)) {
                std::uint32_t ret_pk = 0;
                const auto [ptr, ec] = std::from_chars(passkey.data(), passkey.data() + passkey.size(), ret_pk);

                if (ec != std::errc{} || ptr != passkey.data() + passkey.size() || passkey.size() > 6) {
                    std::cerr << "Invalid input for passkey: must be up to 6 digits\n";
                    throw DBus::Error("org.bluez.Error.Rejected", "invalid passkey");
                }

                return ret_pk;
            }
        } else if (ret == 0) {
            std::cout << "\nNo passkey entered in time\n";
            pairing_timed_out = true;
            throw DBus::Error("org.bluez.Error.Rejected", "timed out");
        } else {
            std::cerr << "Error waiting for passkey input\n";
        }

        throw DBus::Error("org.bluez.Error.Rejected", "error");
    }


    std::uint32_t on_request_passkey(const DBus::Path &device) {
        if (debug_messages) {
            std::cout << "Received request for pass key for device: " << device << "\n";
        }

        return get_passkey();
    }

    /*
    void on_request_confirmation(DBus::Path device, uint32_t passkey) {
        std::cout << "Confirming passkey " << passkey << " for device: " << device << "\n";
    }

    void on_authorize_service(DBus::Path device, std::string uuid) {
        std::cout << "Authorizing service " << uuid << " for device: " << device << "\n";
    }
    */

    void find_managed_glucose_devices(ManagedObjectsMap result) {
        for (auto &[path, interfaces]: result) {
            add_glucose_device(path, interfaces, false);
        }
    }

    void list_devices() {
        {
            int count = 1;
            std::scoped_lock lock(devices_vector_mutex);
            for (const auto &device: glucose_devices) {
                std::cout << "[" << count << "] " << device.name << "\n";
                count++;
            }
        }
    }

    bool get_selection() {
        std::cout << "Enter device number: " << std::flush;

        pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};


        // Wait up to 15000 ms (15 seconds) for input to be available
        const int ret = poll(&pfd, 1, user_input_timeout_ms);

        if (ret > 0 && pfd.revents & POLLIN) {
            if (std::string dev_number; std::getline(std::cin, dev_number)) {
                try {
                    {
                        std::scoped_lock lock(devices_vector_mutex);
                        const auto dev_index = std::stoi(dev_number) - 1;
                        if (dev_index < 0 || dev_index >= static_cast<int>(glucose_devices.size())) {
                            std::cerr << "\nInvalid device number\n";
                            return false;
                        }
                        if (debug_messages) {
                            std::cout << std::format("\nSelected: {}\n", glucose_devices[dev_index].name);
                        }
                        selected_device = glucose_devices[dev_index];
                    }
                    return true;
                } catch (const std::exception &e) {
                    std::cerr << "\nInvalid number format: " << e.what() << "\n";
                    return false;
                }
            }
            std::cout << "\ngetline error" << '\n';
            return false;
        }
        if (ret == 0) {
            std::cout << "\nNo device number entered in time\n";
            pairing_timed_out = true;
            return false;
        }

        std::cout << "\nUnknown error waiting for passkey input\n";

        return false;
    }


    Characteristic get_characteristic(const std::string &path, const PropertyMap &props) {
        Characteristic characteristic{.path = path};

        // Bind variant by const reference, then make a lightweight non-const copy
        for (const auto &[key, const_variant]: props) {
            DBus::Variant variant = const_variant;

            try {
                if (key == "UUID") {
                    characteristic.uuid = variant.to_string();
                } else if (key == "Notifying") {
                    characteristic.notifying = variant.to_bool();
                } else if (key == "WriteAcquired") {
                    characteristic.write_acquired = variant.to_bool();
                } else if (key == "NotifyAcquired") {
                    characteristic.notify_acquired = variant.to_bool();
                } else if (key == "Flags") {
                    for (auto flags = variant.to_vector<std::string>(); const auto &flag: flags) {
                        if (flag == "read") {
                            characteristic.flag_read = true;
                        } else if (flag == "write") {
                            characteristic.flag_write = true;
                        } else if (flag == "notify") {
                            characteristic.flag_notify = true;
                        } else if (flag == "indicate") {
                            characteristic.flag_indicate = true;
                        }
                    }
                }
            } catch (const std::exception &e) {
                std::cout << "<Error unpacking: " << e.what() << ">";
            }
        }

        return characteristic;
    }


    void check_gatt_services(const std::string &device_path, const ManagedObjectsMap &map) {
        for (auto &[path, interfaces]: map) {
            if (path.rfind(device_path + "/", 0) != 0) {
                continue;
            }

            if (auto service_it = interfaces.find("org.bluez.GattService1"); service_it != interfaces.end()) {
                const PropertyMap &property_map = service_it->second;

                if (!property_map.contains("UUID") or !property_map.contains("Primary")) {
                    continue;
                }

                if (debug_messages) {
                    const bool primary = property_map.at("Primary").to_bool();

                    std::cout << "Found Service at: " << path << "\n"
                            << "  UUID:    " << property_map.at("UUID").to_string() << "\n"
                            << "  Primary: " << (primary ? "true" : "false") << "\n";
                }

                if (std::string uuid = property_map.at("UUID").to_string(); uuid == GLUCOSE_SERVICE_UUID) {
                    auto service_path = path;

                    for (auto &[cpath, characteristics]: map) {
                        if (cpath.rfind(service_path + "/", 0) != 0) {
                            continue;
                        }
                        if (auto characteristic_it = characteristics.find("org.bluez.GattCharacteristic1");
                            characteristic_it != characteristics.end()) {
                            const PropertyMap &characteristic_property_map = characteristic_it->second;
                            if (characteristic_property_map.contains("UUID")) {
                                std::string characteristic_uuid = characteristic_property_map.at("UUID").
                                        to_string();

                                if (characteristic_uuid == RECORD_ACCESS_CONTROL_POINT_CHARACTERISTIC_UUID) {
                                    racp_characteristic = get_characteristic(cpath, characteristic_property_map);
                                }
                                if (characteristic_uuid == GLUCOSE_MEASUREMENT_CHARACTERISTIC_UUID) {
                                    glucose_measurement_characteristic = get_characteristic(
                                        cpath, characteristic_property_map);
                                }
                                if (characteristic_uuid == GLUCOSE_MEASUREMENT_CONTEXT_CHARACTERISTIC_UUID) {
                                    glucose_measurement_context_characteristic = get_characteristic(
                                        cpath, characteristic_property_map);
                                }
                            }
                        }
                    }
                }
            }
        }
    }


    void init() {
        // Create a dispatcher
        dispatcher = DBus::StandaloneDispatcher::create();

        if (debug_messages) {
            std::cout << "Dispatcher created." << '\n';
        }

        // Get connection to system bus
        system_bus_connection = dispatcher->create_connection(DBus::BusType::SYSTEM);
        if (debug_messages) {
            std::cout << "Connected to system bus." << '\n';
        }

        // Create proxy to BlueZ root path
        bluez_root_op = system_bus_connection->create_object_proxy("org.bluez", "/");
        if (debug_messages) {
            std::cout << "Root object proxy created.\n";
        }

        // Create proxy to adapter
        adapter_op = system_bus_connection->create_object_proxy("org.bluez", "/org/bluez/hci0");
        if (debug_messages) {
            std::cout << "Adapter object proxy created.\n";
        }
    }


    void clean_up_pairing_listeners(const std::shared_ptr<DBus::Object> &pairing_agent,
                                    const std::shared_ptr<DBus::ObjectProxy> &bluez_manager_op,
                                    std::shared_ptr<DBus::SignalProxy<void(std::string,
                                                                           std::map<std::string, DBus::Variant>,
                                                                           std::vector<std::string>)> >
                                    device_props_signal,
                                    sigc::connection properties_changed_conn) {
        // Clean up properties changed callback
        properties_changed_conn.disconnect();
        device_props_signal.reset();

        const auto un_register_mp = bluez_manager_op->create_method<void(DBus::Path)>(
            "org.bluez.AgentManager1",
            "UnregisterAgent");

        // Unregister agent
        try {
            (*un_register_mp)(pairing_agent->path());
        } catch ([[maybe_unused]] const DBus::Error &e) {
            // silent ignore
        }

        pairing_agent->unregister();

        if (debug_messages) {
            std::cout << "Unregistered pairing agent\n";
        }
    }

    void clean_up_connected_and_services_resolved() {
        selected_device.connected_pp_conn.disconnect();
        selected_device.connected_pp.reset();
        selected_device.services_resolved_pp_conn.disconnect();
        selected_device.services_resolved_pp.reset();
    }

    void validate_measurements() {
        {
            std::scoped_lock measurement_lock(measurements_mutex);
            std::erase_if(measurements, [](const auto &item) {
                return item.second.value == 0.0 or !item.second.date.ok();
            });
        }
    }
}


int main(const int argc, const char *argv[]) {
    if (auto result = parse_options(argc, argv); result == -1) {
        return EXIT_FAILURE;
    } else if (result == 0) {
        return EXIT_SUCCESS;
    }

    try {
        // Initialise dbus proxies and connections
        init();

        // Get managed devices
        if (debug_messages) {
            std::cout << "Retrieving managed objects." << '\n';
        }

        auto object_manager_ip = bluez_root_op->getObjectManagerInterface();
        auto managed_objects_result = object_manager_ip->GetManagedObjects();

        if (debug_messages) {
            std::cout << "Managed objects retrieved.\n";
        }

        // Retrieve glucose devices from managed objects
        if (debug_messages) {
            std::cout << "Find managed glucose service devices." << '\n';
        }

        find_managed_glucose_devices(managed_objects_result);

        if (debug_messages) {
            if (glucose_devices.empty()) {
                std::cout << "No glucose service devices found in managed objects.\n";
            } else {
                std::cout << "Found " << glucose_devices.size() << " glucose service devices in managed objects.\n";
            }
        }

        // Scan for devices

        // Set up BLE discovery listeners

        // Attach function handler to InterfaceAdded
        auto interface_added_conn = object_manager_ip->signal_InterfacesAdded().connect(
            sigc::ptr_fun(&on_interfaces_added));
        if (debug_messages) {
            std::cout << "Registered listener for InterfacesAdded.\n";
        }


        // Define the hardware discovery filter parameters

        // BlueZ SetDiscoveryFilter expects an "a{sv}" (std::map<std::string, DBus::Variant>)
        PropertyMap discovery_filter;

        // Add the standard Glucose Service UUID (0x1808) to filter
        std::vector<std::string> uuids = {GLUCOSE_SERVICE_UUID};
        DBus::Variant uuid_filter(uuids);
        discovery_filter["UUIDs"] = uuid_filter;

        // Restrict the physical radio scan to Low Energy (LE) only
        discovery_filter["Transport"] = DBus::Variant(std::string("le"));

        // Receive duplicate data for RSSI and/or AdvFlags
        discovery_filter["DuplicateData"] = DBus::Variant(true);

        // Create SetDiscoveryFilter method proxy on adapter interface
        auto set_filter_mp = adapter_op->create_method<void(PropertyMap)>(
            "org.bluez.Adapter1",
            "SetDiscoveryFilter");

        if (debug_messages) {
            std::cout << "Applying Glucose Profile UUID discovery filter (0x1808)\n";
        }

        // Call the set filter proxy
        (*set_filter_mp)(discovery_filter);

        // Create start_discovery method proxy on adapter interface
        auto start_discovery_mp = adapter_op->create_method<void()>(
            "org.bluez.Adapter1",
            "StartDiscovery");
        if (debug_messages) {
            std::cout << "StartDiscovery method created.\n";
        }

        // Create stop_discovery method proxy on adapter interface
        auto stop_discovery_mp = adapter_op->create_method<void()>(
            "org.bluez.Adapter1",
            "StopDiscovery");
        if (debug_messages) {
            std::cout << "StopDiscovery method created.\n";
        }

        // Call the start discover proxy
        if (debug_messages) {
            std::cout << "Requesting BLE scan from bluetoothd\n";
        }
        (*start_discovery_mp)();

        // Sleep N seconds
        std::cout << "Scanning for " << static_cast<int>(scan_duration_secs) << " seconds...\n";
        std::this_thread::sleep_for(std::chrono::seconds(scan_duration_secs));

        // Call the stop discover proxy
        (*stop_discovery_mp)();
        if (debug_messages) {
            std::cout << "Stopping BLE scan\n";
        }

        // Clean up callback for InterfacesAdded
        interface_added_conn.disconnect();

        if (debug_messages) {
            std::cout << "Deregistered listener for InterfacesAdded.\n";
            std::cout << "Discovery ended.\n";
        }


        // Clean up callback handlers for AdvertisingFlags
        if (debug_messages) {
            std::cout << "Deregistering listeners for AdvertisingFlags" << '\n';
        }

        {
            std::scoped_lock lock(devices_vector_mutex);
            for (auto &device: glucose_devices) {
                device.adv_flags_pp_conn.disconnect();
                device.adv_flags_pp.reset();
            }
        }


        // Clean up callback handlers for RSSI
        if (debug_messages) {
            std::cout << "Deregistering listeners for RSSI" << '\n';
        }

        {
            std::scoped_lock lock(devices_vector_mutex);
            for (auto &device: glucose_devices) {
                device.rssi_pp_conn.disconnect();
                device.rssi_pp.reset();
            }
        }


        if (debug_messages) {
            std::cout << "Glucose devices found: " << glucose_devices.size() << "\n";
        }

        uint8_t active_devices_count = 0;


        {
            std::scoped_lock lock(devices_vector_mutex);
            active_devices_count = std::ranges::count_if(glucose_devices, [](const auto &item) {
                return item.active;
            });
        }

        if (debug_messages) {
            std::cout << "Active glucose devices found: " << static_cast<int>(active_devices_count) << "\n";
        }

        // Exit if no devices found
        if (active_devices_count == 0) {
            std::cout << "No glucose devices found. Exiting.\n";
            return EXIT_SUCCESS;
        }

        // Remove all inactive devices
        {
            std::unique_lock lock(devices_vector_mutex);

            std::erase_if(glucose_devices, [](const GlucoseDevice &device) {
                return device.active == false;
            });
        }
        // Ask user to select device if more than one is found
        // Exit if user selects invalid device
        // Select device if only one exists
        if (active_devices_count > 1) {
            std::cout << "More than one glucose device found. Please select one.\n";
            list_devices();
            if (!get_selection()) {
                std::cout << "Invalid selection. Exiting.\n";
                return EXIT_FAILURE;
            }
        } else {
            selected_device = glucose_devices[0];
        }

        std::cout << "Selected device: " << selected_device.name << "\n";


        // Selected device must be active
        // if (!selected_device.active) {
        //     std::cout << "Selected device is not turned on. Turn on device and try again.\n";
        //     return EXIT_SUCCESS;
        // }


        // Selected device must be discoverable, if not bonded
        if (!selected_device.bonded && !selected_device.discoverable) {
            std::cout << "Selected device is not discoverable. Set device to pairing mode and try again.\n";
            return EXIT_SUCCESS;
        }

        // If it is not bonded, initiate pairing
        if (!selected_device.bonded && selected_device.discoverable) {
            std::cout << "Device is not bonded. Pairing required.\n";


            // Handle pairing
            if (debug_messages) {
                std::cout << "Handling pairing.\n";
            }

            // Create agent to handle pairing, as local object
            std::string agent_path = "/temp_agent/glucose_device_authenticator";
            auto pairing_agent = system_bus_connection->create_object(agent_path);
            if (debug_messages) {
                std::cout << "Created local pairing agent\n";
            }

            // Create callback handler for RequestPasskey
            auto passkey_requested_method = pairing_agent->create_method<std::uint32_t(DBus::Path)>(
                "org.bluez.Agent1",
                "RequestPasskey",
                sigc::ptr_fun(&on_request_passkey)
            );
            if (debug_messages) {
                std::cout << "Pairing method created on local agent with callback listener function\n";
            }

            // Create bluez manager proxy for registering local agent and default agent for passkey
            auto bluez_manager_op = system_bus_connection->create_object_proxy("org.bluez", "/org/bluez");

            // Create register agent, to register pairing agent, as proxy object
            auto register_mp = bluez_manager_op->create_method<void(DBus::Path, std::string)>(
                "org.bluez.AgentManager1",
                "RegisterAgent");

            // Register agent
            (*register_mp)(pairing_agent->path(), "KeyboardOnly");
            if (debug_messages) {
                std::cout << "Registered pairing agent\n";
            }

            // Create request default agent, to register agent as default handler, as proxy object
            auto request_default_agent_mp = bluez_manager_op->create_method<void(DBus::Path)>(
                "org.bluez.AgentManager1",
                "RequestDefaultAgent");

            // Set agent as default handler
            (*request_default_agent_mp)(pairing_agent->path());
            if (debug_messages) {
                std::cout << "Registered pairing agent as default agent\n";
            }

            // Create Pair method proxy
            auto pair_method_proxy = selected_device.op->create_method<void()>("org.bluez.Device1", "Pair");

            // Add callback listener for PropertiesChanged
            auto device_props_signal = selected_device.op->create_signal<PropertiesChangedSignature>(
                "org.freedesktop.DBus.Properties",
                "PropertiesChanged"
            );

            auto properties_changed_conn = device_props_signal->connect(
                sigc::bind(sigc::ptr_fun(&on_properties_changed_when_pairing), selected_device.path));

            if (debug_messages) {
                std::cout << "Registered callback listener for PropertiesChanged\n";
            }

            // Initiate pairing
            try {
                (*pair_method_proxy)();
                std::cout << "Pairing completed.\n";
            } catch (const DBus::ErrorNoReply &e) {
                clean_up_pairing_listeners(pairing_agent, bluez_manager_op, device_props_signal,
                                           properties_changed_conn);

                // Handle timeout (e.g., user took too long to enter PIN)
                std::cerr << "Error: no reply: " << e.what() << "\n";
                // std::abort();
                return EXIT_FAILURE;
            } catch (const DBus::Error &e) {
                clean_up_pairing_listeners(pairing_agent, bluez_manager_op, device_props_signal,
                                           properties_changed_conn);

                if (pairing_timed_out) {
                    std::cerr << "Pairing error: timed out" << std::endl;
                } else {
                    std::cerr << "Pairing error: name: " << e.name() << ", what: " << e.what() << std::endl;
                }

                // Clean up callback handler for pairing and properties changed?
                return EXIT_FAILURE;
            }

            clean_up_pairing_listeners(pairing_agent, bluez_manager_op, device_props_signal,
                                       properties_changed_conn);
        } else {
            if (debug_messages) {
                std::cout << "Device is already bonded\n";
            }
        }


        // Connect to selected device, if not connected or services are not resolved
        if (!selected_device.connected || !selected_device.services_resolved) {
            std::cout << "Connecting to selected device.\n";
            auto connect_method_proxy = selected_device.op->create_method<void()>("org.bluez.Device1", "Connect");
            auto connect_call = connect_method_proxy->create_call_message();

            // Add property change handler for Connected and ServicesResolved
            selected_device.connected_pp = selected_device.op->create_property<bool>(
                "org.bluez.Device1",
                "Connected"
            );
            selected_device.connected_pp_conn = selected_device.connected_pp->signal_property_changed().connect(
                sigc::bind(sigc::ptr_fun(&on_connected_changed_when_connecting), selected_device.path));


            selected_device.services_resolved_pp = selected_device.op->create_property<bool>(
                "org.bluez.Device1",
                "ServicesResolved"
            );
            selected_device.services_resolved_pp_conn = selected_device.services_resolved_pp->
                    signal_property_changed().
                    connect(
                        sigc::bind(sigc::ptr_fun(&on_services_resolved_changed_when_connecting),
                                   selected_device.path));


            // Blocking call, wait for max 5 second
            try {
                auto return_message = connect_method_proxy->call(connect_call, 5000);
            } catch ([[maybe_unused]] const DBus::Error &e) {
                clean_up_connected_and_services_resolved();
                std::cout << "Device connection failure. Is device turned on?" << std::endl;
                return EXIT_FAILURE;
            }

            // Wait for connected event
            bool initial_connected = selected_device.connected_pp->value();

            if (debug_messages) {
                std::cout << "Init - Connected: " << initial_connected << std::endl;
            }

            {
                std::unique_lock lock(connect_mutex);

                if (initial_connected) {
                    selected_device.connected = true;
                }

                connect_cv.wait_for(lock, 8000ms, [] {
                    return selected_device.connected;
                });
            }

            // Check selected device is connected, exit otherwise
            if (!selected_device.connected) {
                clean_up_connected_and_services_resolved();

                std::cerr << "Failed to connect to selected device. Exiting.\n";


                return EXIT_FAILURE;
            }


            // Wait for services resolved event
            bool initial_resolved = selected_device.services_resolved_pp->value();
            if (debug_messages) {
                std::cout << "Init - Services resolved: " << initial_resolved << std::endl;
            }

            {
                std::unique_lock lock(connect_mutex);

                if (initial_resolved) {
                    selected_device.services_resolved = true;
                }

                connect_cv.wait_for(lock, 8000ms, [] {
                    return selected_device.services_resolved;
                });
            }

            clean_up_connected_and_services_resolved();

            if (debug_messages) {
                std::cout << "Device bonded: " << std::boolalpha << selected_device.bonded << std::noboolalpha <<
                        "\n";
                std::cout << "Device connected: " << std::boolalpha << selected_device.connected << std::noboolalpha
                        <<
                        "\n";
                std::cout << "Services resolved: " << std::boolalpha << selected_device.services_resolved <<
                        std::noboolalpha << "\n";
            }

            if (!selected_device.services_resolved) {
                std::cerr << "Failed to resolve services. Exiting.\n";
                return EXIT_FAILURE;
            }
        } else {
            if (debug_messages) {
                std::cout << "Device is already connected and services are resolved.\n";
            }
        }


        // Retrieve GATT services from managed objects
        managed_objects_result = object_manager_ip->GetManagedObjects();
        if (debug_messages) {
            std::cout << "Managed objects retrieved.\n";
        }

        // Check for glucose service GATT services
        if (debug_messages) {
            std::cout << "Checking glucose GATT service" << '\n';
        }
        check_gatt_services(selected_device.path, managed_objects_result);


        // Verify characteristics paths
        if (glucose_measurement_characteristic.path.empty()) {
            std::cerr << "Glucose measurement characteristic not found.\n";
            return EXIT_FAILURE;
        }

        if (racp_characteristic.path.empty()) {
            std::cerr << "RACP characteristic not found.\n";
            return EXIT_FAILURE;
        }

        // Set up glucose measurement characteristic
        //
        // Create proxy object to glucose measurement characteristic
        auto glucose_measurement_characteristic_op = system_bus_connection->create_object_proxy(
            "org.bluez", glucose_measurement_characteristic.path);
        if (debug_messages) {
            std::cout << "glucose measurement characteristic object proxy created.\n";
        }

        // Create signal proxy for glucose measurement characteristic properties changed
        auto glucose_measurement_properties_changed_sp = glucose_measurement_characteristic_op->create_signal<
            PropertiesChangedSignature>(
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged");

        // Register listener for glucose measurement characteristic properties changed signal proxy
        DBus::Path gmc_path = glucose_measurement_characteristic_op->path();
        glucose_measurement_properties_changed_sp->connect(
            sigc::bind(sigc::ptr_fun(&on_properties_changed_for_glucose_measurement), gmc_path));
        if (debug_messages) {
            std::cout << "glucose measurement characteristic properties changed signal proxy registered\n";
        }

        // Call StartNotify
        auto glucose_measurement_start_notify_mp = glucose_measurement_characteristic_op->create_method<void()>(
            "org.bluez.GattCharacteristic1",
            "StartNotify"
        );
        (*glucose_measurement_start_notify_mp)();


        // Set up glucose measurement context characteristic, if supported by device

        std::shared_ptr<DBus::ObjectProxy> glucose_measurement_context_characteristic_op;
        std::shared_ptr<DBus::SignalProxy<PropertiesChangedSignature> >
                glucose_measurement_context_properties_changed_sp;
        std::shared_ptr<DBus::MethodProxy<void()> > glucose_measurement_context_start_notify_mp;

        if (!glucose_measurement_context_characteristic.uuid.empty()) {
            // Create proxy object to glucose measurement context characteristic
            glucose_measurement_context_characteristic_op = system_bus_connection->create_object_proxy(
                "org.bluez", glucose_measurement_context_characteristic.path);
            if (debug_messages) {
                std::cout << "glucose measurement context characteristic object proxy created.\n";
            }
            // Create signal proxy for glucose measurement context characteristic properties changed
            glucose_measurement_context_properties_changed_sp =
                    glucose_measurement_context_characteristic_op->create_signal<PropertiesChangedSignature>(
                        "org.freedesktop.DBus.Properties",
                        "PropertiesChanged");

            // Register listener for glucose measurement context characteristic properties changed signal proxy
            DBus::Path gmcc_path = glucose_measurement_context_characteristic_op->path();
            glucose_measurement_context_properties_changed_sp->connect(
                sigc::bind(sigc::ptr_fun(&on_properties_changed_for_glucose_measurement_context), gmcc_path));
            if (debug_messages) {
                std::cout <<
                        "glucose measurement context characteristic properties changed signal proxy registered\n";
            }
            // Call StartNotify
            glucose_measurement_context_start_notify_mp = glucose_measurement_context_characteristic_op->
                    create_method<void()>(
                        "org.bluez.GattCharacteristic1",
                        "StartNotify"
                    );
            (*glucose_measurement_context_start_notify_mp)();
        }

        // Set up record access control point characteristic


        // Create proxy object to  RACP characteristic
        auto racp_characteristic_op = system_bus_connection->create_object_proxy(
            "org.bluez", racp_characteristic.path);
        if (debug_messages) {
            std::cout << "RACP characteristic object proxy created\n";
        }
        // Create signal proxy for RACP characteristic properties changed
        auto racp_properties_changed_sp = racp_characteristic_op->create_signal<PropertiesChangedSignature>(
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged");

        // Register listener for RACP characteristic properties changed signal proxy
        DBus::Path racp_path = racp_characteristic_op->path();
        racp_properties_changed_sp->connect(sigc::bind(sigc::ptr_fun(&on_properties_changed_for_racp), racp_path));
        if (debug_messages) {
            std::cout << "RACP characteristic properties changed signal proxy registered\n";
        }
        // Call StartNotify
        auto racp_start_notify_mp = racp_characteristic_op->create_method<void()>(
            "org.bluez.GattCharacteristic1",
            "StartNotify"
        );
        (*racp_start_notify_mp)();


        // Send command to start receiving all records

        using WriteValueMethod = void(
            std::vector<uint8_t>,
            std::map<std::string, DBus::Variant>);

        auto write_value = racp_characteristic_op->create_method<WriteValueMethod>(
            "org.bluez.GattCharacteristic1",
            "WriteValue"
        );

        std::map<std::string, DBus::Variant> options;
        options["type"] = DBus::Variant(std::string("request"));


        // Wait briefly for device to complete re-init of connection, if bonding exists before app executes.
        // Certain glucose meter(s) initiate queries against GATT services (GAP, CTS) towards host server
        std::this_thread::sleep_for(500ms);

        const std::vector<uint8_t> &data = {1, 1};

        std::cout << "Reading measurements from device.\n";

        try {
            (*write_value)(data, options);
            if (debug_messages) {
                std::cout << "Sent request to device.\n";
            }
        } catch (const DBus::Error &e) {
            clean_up_connected_and_services_resolved();
            std::cerr << "Requesting measurement records from device failed. Operation WriteValue failed: "
                    << e.name() << " - " << e.message() << std::endl;

            return EXIT_FAILURE;
        }


        auto then = std::chrono::steady_clock::now();

        std::unique_lock lock(writing_mutex);
        writing_cv.wait_for(lock, 25000ms, [] { return racp_response_completed; });

        if (racp_report_success) {
            if (debug_messages) {
                std::cout << "RACP write completed.\n";
            }
            auto now = std::chrono::steady_clock::now();

            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - then);
            std::chrono::duration<double> sec = now - then;
            if (debug_messages) {
                std::cout << "Elapsed (integer ms): " << ms.count() << " ms\n";
                std::cout << "Elapsed (fractional sec): " << sec.count() << " s\n";
            }
        } else {
            clean_up_connected_and_services_resolved();

            std::cerr << "RACP write not completed.\n";
            {
                std::scoped_lock measurement_lock(measurements_mutex);
                std::cerr << "Read " << measurements.size() << " measurements" << std::endl;
            }

            return EXIT_FAILURE;
        }



        // Stop notifications on characteristics
        auto racp_stop_notify_mp = racp_characteristic_op->create_method<void()>(
            "org.bluez.GattCharacteristic1",
            "StopNotify"
        );
        try {
            (*racp_stop_notify_mp)();
            if (debug_messages) {
                std::cout << "Sent RACP StopNotify to device.\n";
            }
        } catch (const DBus::Error &e) {
            std::cerr << "RACP StopNotify failed: " << e.name() << " - " << e.message() << std::endl;
        }


        if (!glucose_measurement_context_characteristic.uuid.empty()) {
            auto glucose_measurement_context_stop_notify_mp = glucose_measurement_context_characteristic_op->
                    create_method<void()>(
                        "org.bluez.GattCharacteristic1",
                        "StopNotify"
                    );
            try {
                (*glucose_measurement_context_stop_notify_mp)();
                if (debug_messages) {
                    std::cout << "Sent glucose measurement context StopNotify to device.\n";
                }
            } catch (const DBus::Error &e) {
                std::cerr << "glucose measurement context StopNotify failed: " << e.name() << " - " << e.message()
                        <<
                        std::endl;
            }
        }

        auto glucose_measurement_stop_notify_mp = glucose_measurement_characteristic_op->create_method<void()>(
            "org.bluez.GattCharacteristic1",
            "StopNotify"
        );
        try {
            (*glucose_measurement_stop_notify_mp)();
            if (debug_messages) {
                std::cout << "Sent glucose measurement StopNotify to device.\n";
            }
        } catch (const DBus::Error &e) {
            clean_up_connected_and_services_resolved();
            std::cerr << "glucose measurement StopNotify failed: " << e.name() << " - " << e.message() << std::endl;
        }


        // Clean up connection
        auto disconnect_method_proxy = selected_device.op->create_method<void()>("org.bluez.Device1", "Disconnect");

        // Disconnect device
        try {
            auto return_future_message = disconnect_method_proxy->call_async();
            system_bus_connection->flush();
            if (debug_messages) {
                std::cout << "Device disconnected" << std::endl;
            }
        } catch ([[maybe_unused]] const DBus::Error &e) {
            std::cerr << "Device disconnection failure." << std::endl;
            return EXIT_FAILURE;
        }

        // Remove incomplete or error measurements
        validate_measurements();


        // Write measurements to file
        {
            std::scoped_lock measurement_lock(measurements_mutex);

            std::cout << "Read " << measurements.size() << " measurements." << std::endl;

            if (measurements.empty()) {
                std::cout << "No measurements were recorded." << std::endl;
            } else {
                write_measurements_to_file();
            }
        }
    } catch (const std::exception &e) {
        std::cerr << "D-Bus Error: " << e.what() << std::endl;
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
