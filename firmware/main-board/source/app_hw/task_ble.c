/** Main-board BLE central for the sensor and peripheral for a phone. */
#include "task_ble.h"
#include "task_console.h"
#include "cybsp_bt_config.h"
#include "cybt_platform_config.h"
#include "cycfg_bt_settings.h"
#include "cycfg_gap.h"
#include "cycfg_gatt_db.h"
#include "wiced_bt_stack.h"
#include "wiced_bt_gatt.h"
#include "wiced_timer.h"
#include "wiced_bt_serialize.h"
#include "ble_protocol.h"
#include "task_motion.h"
#include "task_speaker.h"
#include "task_actuator_control.h"
#include "task_eeprom.h"
#include <string.h>

#if CY_BT_CLIENT_MAX_LINKS != 1 || CY_BT_SERVER_MAX_LINKS != 1
#error "Main board requires one sensor client link and one phone server link; regenerate design.cybt"
#endif
#if MAX_LEN_MAIN_BOARD_STATUS != BLE_PHONE_STATUS_SIZE
#error "Phone status packet must be sixteen bytes; regenerate design.cybt"
#endif
#if MAX_LEN_MAIN_BOARD_COMMAND != BLE_PHONE_COMMAND_SIZE
#error "Phone command packet must be three bytes; regenerate design.cybt"
#endif

typedef enum
{
    BLE_NOT_STARTED,
    BLE_STARTING,
    BLE_ENABLED,
    BLE_FAILED,
    BLE_DISABLED
} ble_state_t;

static ble_state_t ble_state = BLE_NOT_STARTED;

typedef enum
{
    LINK_IDLE, LINK_SCANNING, LINK_CONNECTING, LINK_SERVICE,
    LINK_CHARACTERISTICS, LINK_DESCRIPTORS, LINK_SUBSCRIBING,
    LINK_READY, LINK_DISCONNECTING, LINK_CANCELING
} link_phase_t;

/* Only BT callbacks (including the WICED timer) mutate this context. The CLI
 * takes a critical-section snapshot; it never calls stack APIs itself.
 */
static struct
{
    link_phase_t phase;
    bool scanning;
    uint16_t conn_id;
    uint16_t service_start, service_end;
    uint16_t motion_handle, descriptor_end, cccd_handle;
    uint16_t dispense_handle;
    bool dispense_inflight;
    bool have_sequence;
    uint16_t last_sequence;
    uint32_t received, duplicates, invalid;
    TickType_t phase_tick;
    wiced_bt_device_address_t peer;
    wiced_bt_ble_address_type_t addr_type;
    wiced_bt_dev_role_t role;
} sensor;
/* conn_id == 0 means disconnected. Each link has its own identity and role. */
static struct
{
    uint16_t conn_id;
    wiced_bt_device_address_t peer;
    wiced_bt_ble_address_type_t addr_type;
    wiced_bt_dev_role_t role;
} phone;
static bool advertising;
/* Marks heap-owned server responses; sensor client buffers use NULL context. */
static const char phone_response_context;
static wiced_timer_t recovery_timer;
static bool timer_initialized;
static const uint8_t service_uuid[16] = BLE_SENSOR_SERVICE_UUID_BYTES;
static const uint8_t motion_uuid[16] = BLE_MOTION_UUID_BYTES;
static const uint8_t dispense_uuid[16] = BLE_DISPENSE_UUID_BYTES;
/* Retained permanently: send_write borrows data until BUFFER_TRANSMITTED. */
static uint8_t enable_notifications[2] = {1u, 0u};
static uint8_t dispense_packet[BLE_DISPENSE_PACKET_SIZE];

/* Written from task context under a critical section, consumed in BT context.
 * Kept outside `sensor` so a request survives disconnects and stack restarts.
 */
static bool dispense_pending;
static uint16_t dispense_sequence;
static uint32_t dispense_sent;

static void scan_callback(wiced_bt_ble_scan_results_t *result, uint8_t *advert);
static wiced_bt_gatt_status_t gatt_callback(wiced_bt_gatt_evt_t event,
                                          wiced_bt_gatt_event_data_t *data);

static void set_phase(link_phase_t phase)
{
    sensor.phase = phase;
    sensor.phase_tick = xTaskGetTickCount();
}

/* BT context only. Sends the latest pending dispense-ready packet if the link
 * is subscribed and no write is outstanding. Failures retry from the timer.
 */
static void try_send_dispense(void)
{
    if (sensor.phase != LINK_READY || sensor.dispense_handle == 0u || sensor.dispense_inflight)
        return;
    taskENTER_CRITICAL();
    bool pending = dispense_pending;
    uint16_t sequence = dispense_sequence;
    taskEXIT_CRITICAL();
    if (!pending)
        return;

    dispense_packet[0] = BLE_PROTOCOL_VERSION;
    dispense_packet[1] = BLE_EVENT_DISPENSE_READY;
    dispense_packet[2] = (uint8_t)(sequence & 0xffu);
    dispense_packet[3] = (uint8_t)(sequence >> 8);
    wiced_bt_gatt_write_hdr_t write = {
        .handle = sensor.dispense_handle, .len = sizeof(dispense_packet),
        .auth_req = GATT_AUTH_REQ_NONE
    };
    if (wiced_bt_gatt_client_send_write(sensor.conn_id, GATT_REQ_WRITE, &write,
                                        dispense_packet, NULL) == WICED_BT_GATT_SUCCESS)
        sensor.dispense_inflight = true;
    else
        task_print_warning("BLE dispense-ready write request failed; will retry.\r\n");
}

static void dispense_kick(void *argument)
{
    (void)argument;
    try_send_dispense();
}

static bool uuid_matches(const wiced_bt_uuid_t *uuid, const uint8_t expected[16])
{
    return uuid->len == 16u && memcmp(uuid->uu.uuid128, expected, 16u) == 0;
}

static void start_phone_advertising(void)
{
    if (ble_state != BLE_ENABLED || phone.conn_id != 0u || advertising ||
        sensor.conn_id == 0u || sensor.scanning || sensor.phase == LINK_DISCONNECTING)
        return;
    wiced_result_t result = wiced_bt_start_advertisements(BTM_BLE_ADVERT_UNDIRECTED_HIGH,
                                                         BLE_ADDR_PUBLIC, NULL);
    if (result == WICED_BT_SUCCESS || result == WICED_BT_PENDING)
    {
        advertising = true;
        task_print_info("BLE advertising for phone as ECE453 Main.\r\n");
    }
    else
        task_print_warning("BLE phone advertising failed: 0x%lx; will retry.\r\n",
                           (unsigned long)result);
}

static void start_scan(void)
{
    if (ble_state != BLE_ENABLED || sensor.conn_id != 0u || sensor.phase != LINK_IDLE)
        return;
    if (advertising)
    {
        /* Wait for ADV_STATE_CHANGED/NONE before scanning. Established phone
         * connections remain active throughout sensor reconnection. */
        wiced_bt_start_advertisements(BTM_BLE_ADVERT_OFF, BLE_ADDR_PUBLIC, NULL);
        return;
    }
    set_phase(LINK_SCANNING);
    wiced_result_t result = wiced_bt_ble_scan(BTM_BLE_SCAN_TYPE_HIGH_DUTY,
                                             WICED_TRUE, scan_callback);
    if (result == WICED_BT_PENDING || result == WICED_BT_SUCCESS)
    {
        sensor.scanning = true;
        task_print_info("BLE scanning for motion sensor.\r\n");
    }
    else
    {
        set_phase(LINK_IDLE);
        task_print_warning("BLE scan start failed: 0x%lx; will retry.\r\n", (unsigned long)result);
    }
}

static void disconnect_sensor(const char *reason)
{
    task_print_warning("BLE sensor: %s\r\n", reason);
    set_phase(LINK_DISCONNECTING);
    /* A rejected disconnect is retried by the recovery timer. */
    wiced_bt_gatt_status_t status = wiced_bt_gatt_disconnect(sensor.conn_id);
    if (status != WICED_BT_GATT_SUCCESS)
        task_print_warning("BLE disconnect request failed: 0x%x\r\n", status);
}

static void discover(wiced_bt_gatt_discovery_type_t type, link_phase_t phase,
                     uint16_t start, uint16_t end)
{
    wiced_bt_gatt_discovery_param_t parameters = {0};
    parameters.s_handle = start;
    parameters.e_handle = end;
    if (type == GATT_DISCOVER_SERVICES_BY_UUID)
    {
        parameters.uuid.len = sizeof(service_uuid);
        memcpy(parameters.uuid.uu.uuid128, service_uuid, sizeof(service_uuid));
    }
    set_phase(phase);
    wiced_bt_gatt_status_t status = wiced_bt_gatt_client_send_discover(
        sensor.conn_id, type, &parameters);
    if (status != WICED_BT_GATT_SUCCESS)
        disconnect_sensor("discovery request failed");
}

/* WICED timers run with stack processing, serializing all client operations.
 * The one-second heartbeat backs off retries and bounds stalled procedures.
 */
static void recovery_callback(wiced_timer_callback_arg_t argument)
{
    (void)argument;
    if (ble_state != BLE_ENABLED)
        return;
    TickType_t elapsed = xTaskGetTickCount() - sensor.phase_tick;
    if (sensor.phase == LINK_IDLE && elapsed >= pdMS_TO_TICKS(2000u))
        start_scan();
    else if (sensor.phase == LINK_CONNECTING && elapsed >= pdMS_TO_TICKS(30000u))
    {
        task_print_warning("BLE sensor connection timed out; canceling.\r\n");
        set_phase(LINK_CANCELING);
        wiced_bt_gatt_cancel_connect(sensor.peer, WICED_TRUE);
    }
    else if (sensor.phase == LINK_CANCELING && elapsed >= pdMS_TO_TICKS(5000u))
    {
        /* Wait for the terminal connection callback before starting new work. */
        sensor.phase_tick = xTaskGetTickCount();
        wiced_bt_gatt_cancel_connect(sensor.peer, WICED_TRUE);
    }
    else if (sensor.phase == LINK_DISCONNECTING && elapsed >= pdMS_TO_TICKS(5000u))
    {
        sensor.phase_tick = xTaskGetTickCount();
        wiced_bt_gatt_disconnect(sensor.conn_id);
    }
    else if (sensor.conn_id != 0u && sensor.phase != LINK_READY &&
             sensor.phase != LINK_DISCONNECTING && elapsed >= pdMS_TO_TICKS(15000u))
        disconnect_sensor("discovery/subscription timed out");
    else if (sensor.phase == LINK_READY)
        try_send_dispense();
    start_phone_advertising();
}

static bool advertises_sensor(uint8_t *advert)
{
    /* The vendor parser handles the stack-owned legacy advertising buffer. */
    const wiced_bt_ble_advert_type_t types[] = {
        BTM_BLE_ADVERT_TYPE_128SRV_COMPLETE, BTM_BLE_ADVERT_TYPE_128SRV_PARTIAL
    };
    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); ++i)
    {
        uint8_t length = 0;
        uint8_t *uuids = wiced_bt_ble_check_advertising_data(advert, types[i], &length);
        if (uuids == NULL || length % 16u != 0u)
            continue;
        for (unsigned offset = 0; offset + 16u <= length; offset += 16u)
            if (memcmp(uuids + offset, service_uuid, sizeof(service_uuid)) == 0)
                return true;
    }
    return false;
}

static void scan_callback(wiced_bt_ble_scan_results_t *result, uint8_t *advert)
{
    if (result == NULL)
    {
        sensor.scanning = false;
        if (sensor.phase == LINK_SCANNING)
            set_phase(LINK_IDLE);
        return;
    }
    if (sensor.phase != LINK_SCANNING || advert == NULL || !advertises_sensor(advert))
        return;

    memcpy(sensor.peer, result->remote_bd_addr, sizeof(sensor.peer));
    sensor.addr_type = result->ble_addr_type;
    set_phase(LINK_CONNECTING); /* Ignore further results, including scan responses. */
    wiced_result_t stop = wiced_bt_ble_scan(BTM_BLE_SCAN_TYPE_NONE, WICED_TRUE, scan_callback);
    if (stop != WICED_BT_SUCCESS && stop != WICED_BT_PENDING)
    {
        task_print_warning("BLE could not stop scan: 0x%lx\r\n", (unsigned long)stop);
        set_phase(LINK_SCANNING);
        return;
    }
    sensor.scanning = false;
    task_print_info("BLE sensor found; connecting.\r\n");
    if (!wiced_bt_gatt_le_connect(sensor.peer, sensor.addr_type,
                                  BLE_CONN_MODE_HIGH_DUTY, WICED_TRUE))
    {
        task_print_warning("BLE connection request rejected; will retry.\r\n");
        set_phase(LINK_IDLE);
    }
}

static void discovery_result(const wiced_bt_gatt_discovery_result_t *result)
{
    if (result->conn_id != sensor.conn_id)
        return;
    if (sensor.phase == LINK_SERVICE && result->discovery_type == GATT_DISCOVER_SERVICES_BY_UUID)
    {
        const wiced_bt_gatt_group_value_t *service = &result->discovery_data.group_value;
        if (sensor.service_start == 0u && service->s_handle != 0u &&
            service->e_handle >= service->s_handle)
        {
            sensor.service_start = service->s_handle;
            sensor.service_end = service->e_handle;
        }
    }
    else if (sensor.phase == LINK_CHARACTERISTICS &&
             result->discovery_type == GATT_DISCOVER_CHARACTERISTICS)
    {
        const wiced_bt_gatt_char_declaration_t *characteristic =
            &result->discovery_data.characteristic_declaration;
        if (sensor.dispense_handle == 0u && uuid_matches(&characteristic->char_uuid, dispense_uuid) &&
            (characteristic->characteristic_properties & GATT_CHAR_PROPERTIES_BIT_WRITE) != 0u)
            sensor.dispense_handle = characteristic->val_handle;
        /* Independent of the dispense match: a following characteristic still
         * bounds the motion characteristic's descriptor range below. */
        if (sensor.motion_handle == 0u && uuid_matches(&characteristic->char_uuid, motion_uuid) &&
            (characteristic->characteristic_properties & GATT_CHAR_PROPERTIES_BIT_NOTIFY) != 0u)
        {
            sensor.motion_handle = characteristic->val_handle;
            sensor.descriptor_end = sensor.service_end;
        }
        else if (sensor.motion_handle != 0u && characteristic->handle > sensor.motion_handle &&
                 characteristic->handle <= sensor.descriptor_end)
            sensor.descriptor_end = characteristic->handle - 1u;
    }
    else if (sensor.phase == LINK_DESCRIPTORS &&
             result->discovery_type == GATT_DISCOVER_CHARACTERISTIC_DESCRIPTORS)
    {
        const wiced_bt_gatt_char_descr_info_t *descriptor = &result->discovery_data.char_descr_info;
        if (descriptor->type.len == 2u && descriptor->type.uu.uuid16 == 0x2902u &&
            descriptor->handle > sensor.motion_handle && descriptor->handle <= sensor.descriptor_end)
            sensor.cccd_handle = descriptor->handle;
    }
}

static void discovery_complete(const wiced_bt_gatt_discovery_complete_t *complete)
{
    if (complete->conn_id != sensor.conn_id)
        return;
    if (complete->status != WICED_BT_GATT_SUCCESS &&
        complete->status != WICED_BT_GATT_ATTRIBUTE_NOT_FOUND)
    {
        disconnect_sensor("discovery returned an error");
        return;
    }
    if (sensor.phase == LINK_SERVICE && complete->discovery_type == GATT_DISCOVER_SERVICES_BY_UUID)
    {
        if (sensor.service_start == 0u)
            disconnect_sensor("motion service not found");
        else
            discover(GATT_DISCOVER_CHARACTERISTICS, LINK_CHARACTERISTICS,
                     sensor.service_start, sensor.service_end);
    }
    else if (sensor.phase == LINK_CHARACTERISTICS &&
             complete->discovery_type == GATT_DISCOVER_CHARACTERISTICS)
    {
        if (sensor.motion_handle == 0u || sensor.motion_handle >= sensor.descriptor_end)
            disconnect_sensor("Notify motion characteristic or descriptor range missing");
        else
            discover(GATT_DISCOVER_CHARACTERISTIC_DESCRIPTORS, LINK_DESCRIPTORS,
                     sensor.motion_handle + 1u, sensor.descriptor_end);
    }
    else if (sensor.phase == LINK_DESCRIPTORS &&
             complete->discovery_type == GATT_DISCOVER_CHARACTERISTIC_DESCRIPTORS)
    {
        if (sensor.cccd_handle == 0u)
        {
            disconnect_sensor("motion CCCD not found");
            return;
        }
        wiced_bt_gatt_write_hdr_t write = {
            .handle = sensor.cccd_handle, .len = sizeof(enable_notifications),
            .auth_req = GATT_AUTH_REQ_NONE
        };
        set_phase(LINK_SUBSCRIBING);
        if (wiced_bt_gatt_client_send_write(sensor.conn_id, GATT_REQ_WRITE, &write,
                                            enable_notifications, NULL) != WICED_BT_GATT_SUCCESS)
            disconnect_sensor("CCCD write request failed");
    }
}

static void operation_complete(const wiced_bt_gatt_operation_complete_t *complete)
{
    if (complete->conn_id != sensor.conn_id)
        return;
    if (complete->op == GATTC_OPTYPE_WRITE_WITH_RSP && sensor.phase == LINK_SUBSCRIBING)
    {
        if (complete->status != WICED_BT_GATT_SUCCESS ||
            complete->response_data.handle != sensor.cccd_handle)
            disconnect_sensor("CCCD subscription failed");
        else
        {
            set_phase(LINK_READY);
            task_print_info("BLE sensor subscribed; waiting for motion.\r\n");
            if (sensor.dispense_handle == 0u)
                task_print_warning("BLE sensor has no dispense-ready characteristic.\r\n");
            try_send_dispense();
        }
    }
    else if (complete->op == GATTC_OPTYPE_WRITE_WITH_RSP && sensor.phase == LINK_READY &&
             sensor.dispense_inflight)
    {
        sensor.dispense_inflight = false;
        uint16_t sent = (uint16_t)dispense_packet[2] | ((uint16_t)dispense_packet[3] << 8);
        if (complete->status != WICED_BT_GATT_SUCCESS ||
            complete->response_data.handle != sensor.dispense_handle)
        {
            task_print_warning("BLE dispense-ready write failed: 0x%x; will retry.\r\n",
                               (unsigned)complete->status);
            return;
        }
        taskENTER_CRITICAL();
        bool newer = dispense_sequence != sent;
        if (!newer)
            dispense_pending = false;
        taskEXIT_CRITICAL();
        ++dispense_sent;
        task_print_info("Dispenser told it may release a ball (sequence=%u).\r\n", (unsigned)sent);
        if (newer)
            try_send_dispense();
    }
    else if (complete->op == GATTC_OPTYPE_NOTIFICATION && sensor.phase == LINK_READY &&
             complete->response_data.att_value.handle == sensor.motion_handle)
    {
        const wiced_bt_gatt_data_t *value = &complete->response_data.att_value;
        /* Notifications contain a handle and value, not a read/blob offset.
         * The shared response structure's offset is not a notification field.
         * The notification status may report link encryption state instead of
         * SUCCESS. Unencrypted notifications are valid for this bring-up protocol.
         */
        bool valid_status = complete->status == WICED_BT_GATT_SUCCESS ||
                            complete->status == WICED_BT_GATT_NOT_ENCRYPTED ||
                            complete->status == WICED_BT_GATT_ENCRYPTED_NO_MITM;
        if (!valid_status || value->len != BLE_MOTION_PACKET_SIZE ||
            value->p_data == NULL ||
            value->p_data[0] != BLE_PROTOCOL_VERSION || value->p_data[1] != BLE_EVENT_MOTION_DETECTED)
        {
            ++sensor.invalid;
            task_print_warning("BLE motion rejected: status=0x%x len=%u expected=%u\r\n",
                               (unsigned)complete->status, (unsigned)value->len,
                               (unsigned)BLE_MOTION_PACKET_SIZE);
            if (value->p_data != NULL && value->len != 0u)
            {
                char bytes[32];
                size_t used = 0u;
                unsigned count = value->len < BLE_MOTION_PACKET_SIZE ?
                                 value->len : BLE_MOTION_PACKET_SIZE;
                for (unsigned i = 0u; i < count; ++i)
                    used += (size_t)snprintf(bytes + used, sizeof(bytes) - used,
                                             "%02X ", (unsigned)value->p_data[i]);
                task_print_warning("BLE motion first bytes: %s\r\n", bytes);
            }
            else
                task_print_warning("BLE motion value is empty or NULL.\r\n");
            return;
        }
        uint16_t sequence = (uint16_t)value->p_data[2] | ((uint16_t)value->p_data[3] << 8);
        if (sensor.have_sequence && sensor.last_sequence == sequence)
        {
            ++sensor.duplicates;
            return;
        }
        sensor.have_sequence = true;
        sensor.last_sequence = sequence;
        ++sensor.received;
        task_print_info("Motion detected: sequence=%u\r\n", (unsigned)sequence);
        if (task_motion_post(sequence) != pdPASS)
            task_print_error("Motion event could not be queued.\r\n");
    }
}

static gatt_db_lookup_table_t *phone_attribute(uint16_t handle)
{
    for (unsigned i = 0; i < app_gatt_db_ext_attr_tbl_size; ++i)
        if (app_gatt_db_ext_attr_tbl[i].handle == handle)
            return &app_gatt_db_ext_attr_tbl[i];
    return NULL;
}

/* Server responses own a snapshot until BUFFER_TRANSMITTED, independently of
 * the static sensor write buffers and any subsequent phone read/disconnect. */
static wiced_bt_gatt_status_t phone_request(wiced_bt_gatt_attribute_request_t *request)
{
    if (request->opcode == GATT_REQ_MTU)
        return wiced_bt_gatt_server_send_mtu_rsp(request->conn_id,
                                                request->data.remote_mtu, CY_BT_MTU_SIZE);

    wiced_bt_gatt_status_t status = WICED_BT_GATT_REQ_NOT_SUPPORTED;
    uint16_t handle = 0u, offset = 0u;
    if (request->opcode == GATT_REQ_READ || request->opcode == GATT_REQ_READ_BLOB)
    {
        handle = request->data.read_req.handle;
        offset = request->data.read_req.offset;
    }
    else if (request->opcode == GATT_REQ_READ_BY_TYPE)
    {
        handle = wiced_bt_gatt_find_handle_by_type(request->data.read_by_type.s_handle,
                    request->data.read_by_type.e_handle, &request->data.read_by_type.uuid);
        if (handle == 0u)
            return wiced_bt_gatt_server_send_error_rsp(request->conn_id, request->opcode,
                request->data.read_by_type.s_handle, WICED_BT_GATT_ATTRIBUTE_NOT_FOUND);
    }
    else if (request->opcode == GATT_REQ_WRITE)
    {
        handle = request->data.write_req.handle;
        gatt_db_lookup_table_t *attribute = phone_attribute(handle);
        const uint8_t *value = request->data.write_req.p_val;
        uint16_t length = request->data.write_req.val_len;
        status = WICED_BT_GATT_WRITE_NOT_PERMIT;
        if (attribute != NULL && attribute->p_data == app_main_board_command)
        {
            status = WICED_BT_GATT_INVALID_ATTR_LEN;
            if (length == BLE_PHONE_COMMAND_SIZE && value != NULL)
            {
                status = WICED_BT_GATT_INVALID_PDU;
                if (value[0] == BLE_PHONE_COMMAND_VERSION)
                {
                    BaseType_t queued = pdFAIL;
                    if (value[1] == BLE_PHONE_CMD_START_EXTEND && value[2] >= 1u && value[2] <= 3u)
                        queued = task_actuator_hold_start((actuator_t)value[2],
                                                          ACTUATOR_DIRECTION_EXTEND);
                    else if (value[1] == BLE_PHONE_CMD_START_RETRACT && value[2] >= 1u && value[2] <= 3u)
                        queued = task_actuator_hold_start((actuator_t)value[2],
                                                          ACTUATOR_DIRECTION_RETRACT);
                    else if (value[1] == BLE_PHONE_CMD_STOP && value[2] >= 1u && value[2] <= 3u)
                        queued = task_actuator_hold_stop((actuator_t)value[2]);
                    else if (value[1] == BLE_PHONE_CMD_RESET_GAME && value[2] == 0u)
                        queued = task_motion_reset();
                    else if (value[1] == BLE_PHONE_CMD_PUTT_MISSED && value[2] == 0u)
                        queued = task_motion_manual_miss();
                    else if (value[1] == BLE_PHONE_CMD_RESET_STATS && value[2] == 0u)
                        queued = task_motion_stats_reset();
                    else if (value[1] == BLE_PHONE_CMD_PUTT_ENDED && value[2] == 0u)
                        queued = task_motion_putt_ended();
                    else if (value[1] == BLE_PHONE_CMD_SET_MUTE && value[2] <= 1u)
                    {
                        speaker_set_muted(value[2] == 1u);
                        queued = pdPASS;
                    }

                    status = queued == pdPASS ? WICED_BT_GATT_SUCCESS :
                                                WICED_BT_GATT_WRITE_NOT_PERMIT;
                }
            }
        }
        /* DEBUG: log every phone write so dropped/rejected commands are visible. */
        if (attribute != NULL && attribute->p_data == app_main_board_command)
        {
            if (length == BLE_PHONE_COMMAND_SIZE && value != NULL)
                task_print_info("BLE phone cmd: ver=%u op=%u arg=%u -> status=0x%x\r\n",
                                (unsigned)value[0], (unsigned)value[1],
                                (unsigned)value[2], (unsigned)status);
            else
                task_print_info("BLE phone cmd: bad len=%u -> status=0x%x\r\n",
                                (unsigned)length, (unsigned)status);
        }
        if (status == WICED_BT_GATT_SUCCESS)
            return wiced_bt_gatt_server_send_write_rsp(request->conn_id,
                                                       request->opcode, handle);
        return wiced_bt_gatt_server_send_error_rsp(request->conn_id, request->opcode,
                                                   handle, status);
    }
    else if (request->opcode == GATT_REQ_PREPARE_WRITE)
    {
        handle = request->data.write_req.handle;
        status = WICED_BT_GATT_WRITE_NOT_PERMIT;
    }
    else if (request->opcode == GATT_CMD_WRITE || request->opcode == GATT_CMD_SIGNED_WRITE)
        return WICED_BT_GATT_SUCCESS; /* Commands have no ATT response. */

    if (request->opcode == GATT_REQ_READ || request->opcode == GATT_REQ_READ_BLOB ||
        request->opcode == GATT_REQ_READ_BY_TYPE)
    {
        gatt_db_lookup_table_t *attribute = phone_attribute(handle);
        status = WICED_BT_GATT_INVALID_HANDLE;
        if (attribute != NULL && attribute->p_data == app_main_board_status)
        {
            status = WICED_BT_GATT_INVALID_OFFSET;
            if (offset <= attribute->cur_len)
            {
                /* Layout in ble_protocol.h. The putt totals come from the
                 * EEPROM task's RAM copy, so this read never waits on SPI. */
                app_main_board_status[0] = 1u;
                taskENTER_CRITICAL();
                bool pending = dispense_pending;
                taskEXIT_CRITICAL();
                putt_stats_t stats;
                bool stats_valid = eeprom_putt_peek(&stats);
                app_main_board_status[1] = (sensor.conn_id != 0u ? 1u : 0u) |
                    (sensor.phase == LINK_READY ? 2u : 0u) | (pending ? 4u : 0u) |
                    (task_actuator_is_locked() ? BLE_PHONE_STATUS_FLAG_ACTUATORS_LOCKED : 0u) |
                    (stats_valid ? BLE_PHONE_STATUS_FLAG_STATS_VALID : 0u) |
                    (speaker_is_muted() ? BLE_PHONE_STATUS_FLAG_MUTED : 0u) |
                    ((uint8_t)task_motion_last_result() << BLE_PHONE_STATUS_RESULT_SHIFT);
                app_main_board_status[2] = (uint8_t)sensor.last_sequence;
                app_main_board_status[3] = (uint8_t)(sensor.last_sequence >> 8);
                for (unsigned i = 0; i < 4u; ++i)
                {
                    app_main_board_status[4u + i] = (uint8_t)(sensor.received >> (8u * i));
                    app_main_board_status[8u + i] = (uint8_t)(stats.makes >> (8u * i));
                    app_main_board_status[12u + i] = (uint8_t)(stats.misses >> (8u * i));
                }
                uint8_t *response = pvPortMalloc(CY_BT_MTU_SIZE);
                if (response == NULL)
                    status = WICED_BT_GATT_INSUF_RESOURCE;
                else
                {
                    if (request->opcode == GATT_REQ_READ_BY_TYPE)
                    {
                        uint8_t pair_len = 0u;
                        int length = wiced_bt_gatt_put_read_by_type_rsp_in_stream(response,
                            request->len_requested < CY_BT_MTU_SIZE ? request->len_requested : CY_BT_MTU_SIZE,
                            &pair_len, handle, attribute->cur_len, attribute->p_data);
                        status = length > 0 ? wiced_bt_gatt_server_send_read_by_type_rsp(
                            request->conn_id, request->opcode, pair_len, (uint16_t)length,
                            response, (void *)&phone_response_context) : WICED_BT_GATT_INSUF_RESOURCE;
                    }
                    else
                    {
                        uint16_t length = attribute->cur_len - offset;
                        if (length > request->len_requested)
                            length = request->len_requested;
                        if (length > CY_BT_MTU_SIZE - 1u)
                            length = CY_BT_MTU_SIZE - 1u;
                        memcpy(response, attribute->p_data + offset, length);
                        status = wiced_bt_gatt_server_send_read_handle_rsp(request->conn_id,
                            request->opcode, length, response, (void *)&phone_response_context);
                    }
                    if (status == WICED_BT_GATT_SUCCESS)
                        return status;
                    vPortFree(response);
                }
            }
        }
    }
    return wiced_bt_gatt_server_send_error_rsp(request->conn_id, request->opcode, handle, status);
}

static wiced_bt_gatt_status_t gatt_callback(wiced_bt_gatt_evt_t event,
                                          wiced_bt_gatt_event_data_t *data)
{
    switch (event)
    {
        case GATT_CONNECTION_STATUS_EVT:
        {
            const wiced_bt_gatt_connection_status_t *connection = &data->connection_status;
            if (connection->connected)
            {
                if (connection->link_role == HCI_ROLE_PERIPHERAL && phone.conn_id == 0u)
                {
                    phone.conn_id = connection->conn_id;
                    phone.role = connection->link_role;
                    phone.addr_type = connection->addr_type;
                    memcpy(phone.peer, connection->bd_addr, sizeof(phone.peer));
                    advertising = false; /* Connectable advertising stops on connection. */
                    task_print_info("BLE phone connected (conn=%u); sensor link retained.\r\n",
                                    (unsigned)phone.conn_id);
                    break;
                }
                if (connection->link_role != HCI_ROLE_CENTRAL || sensor.conn_id != 0u ||
                    sensor.phase != LINK_CONNECTING ||
                    memcmp(connection->bd_addr, sensor.peer, sizeof(sensor.peer)) != 0)
                {
                    wiced_bt_gatt_disconnect(connection->conn_id);
                    break;
                }
                sensor.conn_id = connection->conn_id;
                sensor.role = connection->link_role;
                sensor.addr_type = connection->addr_type;
                sensor.service_start = sensor.service_end = 0u;
                sensor.motion_handle = sensor.descriptor_end = sensor.cccd_handle = 0u;
                sensor.dispense_handle = 0u;
                sensor.dispense_inflight = false;
                sensor.have_sequence = false;
                task_print_info("BLE sensor connected; discovering service.\r\n");
                discover(GATT_DISCOVER_SERVICES_BY_UUID, LINK_SERVICE, 1u, 0xffffu);
                start_phone_advertising();
            }
            else if (phone.conn_id != 0u && connection->conn_id == phone.conn_id)
            {
                memset(&phone, 0, sizeof(phone));
                task_print_warning("BLE phone disconnected: 0x%x; sensor link retained.\r\n",
                                   connection->reason);
                start_phone_advertising();
            }
            else if ((sensor.conn_id != 0u && connection->conn_id == sensor.conn_id) ||
                     (sensor.conn_id == 0u &&
                      (sensor.phase == LINK_CONNECTING || sensor.phase == LINK_CANCELING) &&
                      memcmp(connection->bd_addr, sensor.peer, sizeof(sensor.peer)) == 0))
            {
                sensor.conn_id = 0u;
                sensor.have_sequence = false;
                sensor.service_start = sensor.service_end = 0u;
                sensor.motion_handle = sensor.descriptor_end = sensor.cccd_handle = 0u;
                sensor.dispense_handle = 0u;
                sensor.dispense_inflight = false;
                set_phase(LINK_IDLE);
                task_print_warning("BLE sensor disconnected: 0x%x; will rescan.\r\n", connection->reason);
            }
            break;
        }
        case GATT_DISCOVERY_RESULT_EVT:
            discovery_result(&data->discovery_result);
            break;
        case GATT_DISCOVERY_CPLT_EVT:
            discovery_complete(&data->discovery_complete);
            break;
        case GATT_OPERATION_CPLT_EVT:
            operation_complete(&data->operation_complete);
            break;
        case GATT_ATTRIBUTE_REQUEST_EVT:
            if ((phone.conn_id != 0u && data->attribute_request.conn_id == phone.conn_id) ||
                (sensor.conn_id != 0u && data->attribute_request.conn_id == sensor.conn_id &&
                 data->attribute_request.opcode == GATT_REQ_MTU))
                return phone_request(&data->attribute_request);
            return WICED_BT_GATT_REQ_NOT_SUPPORTED;
        case GATT_GET_RESPONSE_BUFFER_EVT:
            if (data->buffer_request.len_requested > CY_BT_RX_PDU_SIZE)
                return WICED_BT_GATT_INSUF_RESOURCE;
            data->buffer_request.buffer.p_app_rsp_buffer =
                pvPortMalloc(data->buffer_request.len_requested);
            data->buffer_request.buffer.p_app_ctxt = (void *)&phone_response_context;
            return data->buffer_request.buffer.p_app_rsp_buffer != NULL ?
                WICED_BT_GATT_SUCCESS : WICED_BT_GATT_INSUF_RESOURCE;
        case GATT_APP_BUFFER_TRANSMITTED_EVT:
            if (data->buffer_xmitted.p_app_ctxt == &phone_response_context)
                vPortFree(data->buffer_xmitted.p_app_data);
            break;
        default:
            break;
    }
    return WICED_BT_GATT_SUCCESS;
}

static void set_state(ble_state_t state)
{
    taskENTER_CRITICAL();
    ble_state = state;
    taskEXIT_CRITICAL();
}

/* Runs in the Bluetooth task. Console logging queues messages without waiting. */
static wiced_result_t management_callback(wiced_bt_management_evt_t event,
                                        wiced_bt_management_evt_data_t *data)
{
    switch (event)
    {
        case BTM_ENABLED_EVT:
            if (data->enabled.status == WICED_BT_SUCCESS)
            {
                if (ble_state == BLE_ENABLED)
                    break;
                if (wiced_bt_gatt_register(gatt_callback) != WICED_BT_GATT_SUCCESS)
                {
                    set_state(BLE_FAILED);
                    task_print_error("BLE GATT callback registration failed.\r\n");
                    break;
                }
                /* Configuration and UUIDs come from design.cybt. The name is
                 * in the scan response so the 128-bit service fits in ADV. */
                wiced_bt_ble_advert_elem_t name = {
                    .advert_type = BTM_BLE_ADVERT_TYPE_NAME_COMPLETE,
                    .len = app_gap_device_name_len, .p_data = app_gap_device_name
                };
                if (wiced_bt_gatt_db_init(gatt_database, gatt_database_len, NULL) != WICED_BT_GATT_SUCCESS ||
                    wiced_bt_ble_set_raw_advertisement_data(CY_BT_ADV_PACKET_ELEM_COUNT,
                                                            cy_bt_adv_packet_data) != WICED_BT_SUCCESS ||
                    wiced_bt_ble_set_raw_scan_response_data(1u, &name) != WICED_BT_SUCCESS)
                {
                    set_state(BLE_FAILED);
                    task_print_error("BLE phone GATT/advertising setup failed.\r\n");
                    break;
                }
                if (!timer_initialized)
                {
                    if (wiced_init_timer(&recovery_timer, recovery_callback, NULL,
                                         WICED_SECONDS_PERIODIC_TIMER) != WICED_BT_SUCCESS)
                    {
                        set_state(BLE_FAILED);
                        task_print_error("BLE recovery timer initialization failed.\r\n");
                        break;
                    }
                    timer_initialized = true;
                }
                if (wiced_start_timer(&recovery_timer, 1u) != WICED_BT_SUCCESS)
                {
                    set_state(BLE_FAILED);
                    task_print_error("BLE recovery timer start failed.\r\n");
                    break;
                }
                memset(&sensor, 0, sizeof(sensor));
                memset(&phone, 0, sizeof(phone));
                advertising = false;
                set_state(BLE_ENABLED);
                task_print_info("BLE stack enabled.\r\n");
                start_scan();
            }
            else
            {
                set_state(BLE_FAILED);
                task_print_error("BLE enable failed: 0x%lx\r\n", (unsigned long)data->enabled.status);
            }
            break;

        case BTM_DISABLED_EVT:
            set_state(BLE_DISABLED);
            if (timer_initialized)
                wiced_stop_timer(&recovery_timer);
            memset(&sensor, 0, sizeof(sensor));
            memset(&phone, 0, sizeof(phone));
            advertising = false;
            task_print_warning("BLE stack disabled: reason 0x%02x\r\n", data->disabled.reason);
            break;

        case BTM_BLE_SCAN_STATE_CHANGED_EVT:
            sensor.scanning = data->ble_scan_state_changed != BTM_BLE_SCAN_TYPE_NONE;
            if (!sensor.scanning && sensor.phase == LINK_SCANNING)
                set_phase(LINK_IDLE);
            break;

        case BTM_BLE_ADVERT_STATE_CHANGED_EVT:
            advertising = data->ble_advert_state_changed != BTM_BLE_ADVERT_OFF;
            break;

        case BTM_LOCAL_IDENTITY_KEYS_REQUEST_EVT:
        case BTM_PAIRED_DEVICE_LINK_KEYS_REQUEST_EVT:
            /* No stored keys yet. Let the stack generate fresh local keys. */
            return WICED_BT_ERROR;

        default:
            break;
    }
    return WICED_BT_SUCCESS;
}

static BaseType_t ble_status_command(char *output, size_t size, const char *command)
{
    /* The console transports at most 99 characters per message. Return one
     * short line per invocation so it does not truncate connection/counters.
     */
    static unsigned line;
    static const char *const states[] = {
        "not started", "starting", "enabled", "failed", "disabled"
    };
    static const char *const phases[] = {
        "waiting to scan", "scanning", "connecting", "discovering service",
        "discovering characteristics", "discovering CCCD", "subscribing",
        "ready", "disconnecting", "canceling connection"
    };
    (void)command;
    taskENTER_CRITICAL();
    ble_state_t state = ble_state;
    link_phase_t phase = sensor.phase;
    bool scanning = sensor.scanning;
    uint16_t conn_id = sensor.conn_id;
    uint32_t received = sensor.received, duplicates = sensor.duplicates, invalid = sensor.invalid;
    uint16_t last_sequence = sensor.last_sequence;
    bool dispense_found = sensor.dispense_handle != 0u;
    bool pending = dispense_pending;
    uint32_t sent = dispense_sent;
    uint16_t phone_conn_id = phone.conn_id;
    bool phone_advertising = advertising;
    taskEXIT_CRITICAL();
    if (line == 0u)
        snprintf(output, size, "BLE: %s; sensor=%s\r\n", states[state], phases[phase]);
    else if (line == 1u)
        snprintf(output, size, "scanning=%s connected=%s subscribed=%s conn=%u\r\n",
                 scanning ? "yes" : "no", conn_id != 0u ? "yes" : "no",
                 phase == LINK_READY ? "yes" : "no", (unsigned)conn_id);
    else if (line == 2u)
        snprintf(output, size, "Motion received=%lu duplicates=%lu invalid=%lu last_sequence=%u\r\n",
                 (unsigned long)received, (unsigned long)duplicates, (unsigned long)invalid,
                 (unsigned)last_sequence);
    else if (line == 3u)
        snprintf(output, size, "Dispense characteristic=%s pending=%s sent=%lu\r\n",
                 dispense_found ? "found" : "missing", pending ? "yes" : "no",
                 (unsigned long)sent);
    else
        snprintf(output, size, "Phone connected=%s conn=%u advertising=%s\r\n",
                 phone_conn_id != 0u ? "yes" : "no", (unsigned)phone_conn_id,
                 phone_advertising ? "yes" : "no");
    if (++line < 5u)
        return pdTRUE;
    line = 0u;
    return pdFALSE;
}

static const CLI_Command_Definition_t ble_status_cli = {
    "ble_status", "ble_status: report stack, sensor, phone, motion and dispense state\r\n",
    ble_status_command, 0
};

static void ble_startup(void *argument)
{
    (void)argument;
    task_print_info("Starting BLE stack over BLESS IPC.\r\n");
    cybt_platform_config_init(&cybsp_bt_platform_cfg);
    /* Generated from design.cybt; edit settings in Bluetooth Configurator. */
    wiced_result_t result = wiced_bt_stack_init(management_callback, &wiced_bt_cfg_settings);
    if (result != WICED_BT_SUCCESS)
    {
        set_state(BLE_FAILED);
        task_print_error("BLE stack initialization failed: 0x%lx\r\n", (unsigned long)result);
    }
    /* The porting layer owns the Bluetooth tasks after initialization. */
    vTaskDelete(NULL);
}

BaseType_t task_ble_init(void)
{
    /* Startup-only API: initialization is serialized by main before scheduling. */
    if (ble_state != BLE_NOT_STARTED)
        return pdFAIL;

    set_state(BLE_STARTING);
    TaskHandle_t startup_task;
    if (xTaskCreate(ble_startup, "BLE startup", 1024u, NULL,
                    tskIDLE_PRIORITY + 1u, &startup_task) != pdPASS)
    {
        set_state(BLE_NOT_STARTED);
        return pdFAIL;
    }
    if (FreeRTOS_CLIRegisterCommand(&ble_status_cli) != pdPASS)
    {
        vTaskDelete(startup_task);
        set_state(BLE_NOT_STARTED);
        return pdFAIL;
    }
    return pdPASS;
}

void task_ble_send_dispense_ready(uint16_t sequence)
{
    taskENTER_CRITICAL();
    dispense_sequence = sequence;
    dispense_pending = true;
    bool enabled = ble_state == BLE_ENABLED;
    taskEXIT_CRITICAL();
    /* Stack APIs run only in BT context. If serialization fails or BLE is not
     * up yet, the one-second recovery timer or the next subscription sends it. */
    if (enabled && wiced_bt_serialize_function(dispense_kick, NULL) != WICED_BT_SUCCESS)
        task_print_warning("BLE dispense-ready deferred to the recovery timer.\r\n");
}
