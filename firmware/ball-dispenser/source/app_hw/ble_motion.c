#include "main.h"
#include "ble_motion.h"
#include "task_console.h"
#include "task_vcnl4040.h"
#include "cybsp_bt_config.h"
#include "cybt_platform_config.h"
#include "cybt_platform_interface.h"
#include "cycfg_bt_settings.h"
#include "cycfg_gap.h"
#include "cycfg_gatt_db.h"
#include "wiced_bt_stack.h"
#include "wiced_bt_gatt.h"
#include <string.h>

#define MOTION_HANDLE HDLC_CUSTOM_SERVICE_CUSTOM_CHARACTERISTIC_VALUE
#define CCCD_HANDLE HDLD_CUSTOM_SERVICE_CUSTOM_CHARACTERISTIC_CLIENT_CHAR_CONFIG
#define DISPENSE_HANDLE HDLC_CUSTOM_SERVICE_DISPENSE_READY_VALUE
#define MOTION_QUEUE_DEPTH 8

/* Packet layout shared with the main board's ble_protocol.h: version, event,
 * sequence low, sequence high.  This board notifies MOTION_DETECTED on the
 * motion characteristic after a wave; the main board writes DISPENSE_READY to
 * the dispense-ready characteristic when the putt is over. */
#define MOTION_VERSION 0x01
#define MOTION_EVENT_MOTION_DETECTED 0x01
#define MOTION_EVENT_DISPENSE_READY 0x02

_Static_assert(MAX_LEN_CUSTOM_SERVICE_CUSTOM_CHARACTERISTIC == 4,
               "Motion protocol requires four binary bytes");
_Static_assert(MAX_LEN_CUSTOM_SERVICE_DISPENSE_READY == 4,
               "Dispense-ready protocol requires four binary bytes");
_Static_assert(MAX_LEN_CUSTOM_SERVICE_CUSTOM_CHARACTERISTIC_CLIENT_CHAR_CONFIG == 2,
               "CCCD must contain two bytes");

typedef enum { BLE_STARTING, BLE_ENABLING, BLE_READY, BLE_FAILED, BLE_DISABLED } ble_state_t;
typedef struct { uint16_t sequence; uint32_t session; } motion_event_t;
static QueueHandle_t motion_queue;
/* Shared snapshots are accessed inside critical sections. BLE operations and
 * generated attribute storage are owned exclusively by the Bluetooth task. */
static volatile ble_state_t stack_state = BLE_STARTING;
static volatile uint16_t connection, sequence;
static volatile bool subscribed, congested, pump_pending;
static volatile wiced_bt_ble_advert_mode_t advertising = BTM_BLE_ADVERT_OFF;
static volatile uint32_t session, sent, dropped;
/* Keep startup failures available even if the console was opened after boot. */
static const char *failure_stage = "none";
static uint32_t failure_code;

static void startup_failed(const char *stage, uint32_t code)
{
    taskENTER_CRITICAL();
    failure_stage = stage;
    failure_code = code;
    stack_state = BLE_FAILED;
    taskEXIT_CRITICAL();
    task_print_error("BLE: startup failed at %s: 0x%lx", stage, (unsigned long)code);
}

static bool can_send(void)
{
    return stack_state == BLE_READY && connection != 0 && subscribed;
}

bool ble_motion_submit(void)
{
    motion_event_t event;
    BaseType_t result = pdFAIL;
    taskENTER_CRITICAL();
    event.sequence = ++sequence; /* uint16_t assignment deliberately wraps */
    event.session = session;
    if (motion_queue != NULL && can_send())
        result = xQueueSend(motion_queue, &event, 0);
    if (result != pdPASS)
        ++dropped;
    taskEXIT_CRITICAL();
    return result == pdPASS;
}

static void start_advertising(void)
{
    wiced_result_t result = wiced_bt_start_advertisements(
        BTM_BLE_ADVERT_UNDIRECTED_HIGH, BLE_ADDR_PUBLIC, NULL);
    task_print_info("BLE: advertising request result=0x%lx", (unsigned long)result);
}

/* Runs only in Bluetooth context, including all send calls. Congested events
 * are dropped rather than retried; the sensor never waits for radio buffers. */
static void motion_pump(void *unused)
{
    motion_event_t event;
    (void)unused;
    if (stack_state == BLE_READY && !connection && advertising == BTM_BLE_ADVERT_OFF)
        start_advertising();
    while (xQueueReceive(motion_queue, &event, 0) == pdPASS)
    {
        wiced_bt_gatt_status_t result;
        uint8_t *packet;
        if (!can_send() || event.session != session || congested)
        {
            taskENTER_CRITICAL();
            ++dropped;
            taskEXIT_CRITICAL();
            task_print_warning("BLE: event %u dropped (link/subscription/congestion)", event.sequence);
            continue;
        }
        packet = pvPortMalloc(4);
        if (packet == NULL)
        {
            taskENTER_CRITICAL();
            ++dropped;
            taskEXIT_CRITICAL();
            continue;
        }
        packet[0] = MOTION_VERSION;
        packet[1] = MOTION_EVENT_MOTION_DETECTED;
        packet[2] = (uint8_t)event.sequence;
        packet[3] = (uint8_t)(event.sequence >> 8);
        memcpy(app_custom_service_custom_characteristic, packet, 4);
        result = wiced_bt_gatt_server_send_notification(connection, MOTION_HANDLE, 4, packet, packet);
        taskENTER_CRITICAL();
        if (result == WICED_BT_GATT_SUCCESS)
            ++sent;
        else
            ++dropped;
        taskEXIT_CRITICAL();
        if (result != WICED_BT_GATT_SUCCESS)
            vPortFree(packet);
        /* Successful buffers belong to the stack until BUFFER_TRANSMITTED. */
        task_print_info("BLE: event %u notify result=0x%x", event.sequence, result);
    }
    taskENTER_CRITICAL();
    pump_pending = false;
    taskEXIT_CRITICAL();
}

static gatt_db_lookup_table_t *find_attribute(uint16_t handle)
{
    for (uint16_t i = 0; i < app_gatt_db_ext_attr_tbl_size; ++i)
        if (app_gatt_db_ext_attr_tbl[i].handle == handle)
            return &app_gatt_db_ext_attr_tbl[i];
    return NULL;
}

static bool readable(uint16_t handle)
{
    return handle == HDLC_GAP_DEVICE_NAME_VALUE || handle == HDLC_GAP_APPEARANCE_VALUE || handle == CCCD_HANDLE;
}

/* Replies own copies until transmission completes, so CCCD changes cannot
 * mutate a response already queued for transmission. */
static wiced_bt_gatt_status_t read_attribute(wiced_bt_gatt_attribute_request_t *request)
{
    uint16_t handle = request->data.read_req.handle;
    uint16_t offset = request->data.read_req.offset;
    gatt_db_lookup_table_t *attribute = find_attribute(handle);
    wiced_bt_gatt_status_t error = WICED_BT_GATT_SUCCESS;
    if (!attribute) error = WICED_BT_GATT_INVALID_HANDLE;
    else if (!readable(handle)) error = WICED_BT_GATT_READ_NOT_PERMIT;
    else if (offset > attribute->cur_len) error = WICED_BT_GATT_INVALID_OFFSET;
    if (error != WICED_BT_GATT_SUCCESS)
        return wiced_bt_gatt_server_send_error_rsp(request->conn_id, request->opcode, handle, error);
    uint16_t len = attribute->cur_len - offset;
    if (len > request->len_requested) len = request->len_requested;
    uint8_t *buffer = pvPortMalloc(len ? len : 1);
    if (!buffer)
        return wiced_bt_gatt_server_send_error_rsp(request->conn_id, request->opcode, handle, WICED_BT_GATT_INSUF_RESOURCE);
    memcpy(buffer, attribute->p_data + offset, len);
    error = wiced_bt_gatt_server_send_read_handle_rsp(request->conn_id, request->opcode, len, buffer, buffer);
    if (error != WICED_BT_GATT_SUCCESS) vPortFree(buffer);
    return error;
}

static wiced_bt_gatt_status_t attribute_request(wiced_bt_gatt_attribute_request_t *request)
{
    wiced_bt_gatt_status_t error = WICED_BT_GATT_REQ_NOT_SUPPORTED;
    uint16_t handle = 0;
    switch (request->opcode)
    {
    case GATT_REQ_MTU:
        return wiced_bt_gatt_server_send_mtu_rsp(request->conn_id, request->data.remote_mtu, CY_BT_MTU_SIZE);
    case GATT_REQ_READ:
    case GATT_REQ_READ_BLOB:
        return read_attribute(request);
    case GATT_REQ_READ_BY_TYPE:
    {
        wiced_bt_gatt_read_by_type_t *read = &request->data.read_by_type;
        handle = wiced_bt_gatt_find_handle_by_type(read->s_handle, read->e_handle, &read->uuid);
        gatt_db_lookup_table_t *attribute = find_attribute(handle);
        if (!attribute) { handle = read->s_handle; error = WICED_BT_GATT_ATTRIBUTE_NOT_FOUND; break; }
        if (!readable(handle)) { error = WICED_BT_GATT_READ_NOT_PERMIT; break; }
        uint16_t len = attribute->cur_len + 2;
        if (len > request->len_requested) len = request->len_requested;
        if (len < 2) { error = WICED_BT_GATT_INVALID_PDU; break; }
        uint8_t *buffer = pvPortMalloc(len);
        if (!buffer) { error = WICED_BT_GATT_INSUF_RESOURCE; break; }
        buffer[0] = (uint8_t)handle;
        buffer[1] = (uint8_t)(handle >> 8);
        memcpy(buffer + 2, attribute->p_data, len - 2);
        error = wiced_bt_gatt_server_send_read_by_type_rsp(request->conn_id, request->opcode, len, len, buffer, buffer);
        if (error != WICED_BT_GATT_SUCCESS) vPortFree(buffer);
        return error;
    }
    case GATT_REQ_WRITE:
    {
        wiced_bt_gatt_write_req_t *write = &request->data.write_req;
        handle = write->handle;
        if (handle == DISPENSE_HANDLE)
        {
            /* Putt over: 01 02 seq_low seq_high.  The sequence is the main
             * board's putt counter and is only logged. */
            if (request->conn_id != connection) { error = WICED_BT_GATT_INVALID_HANDLE; break; }
            if (write->offset) { error = WICED_BT_GATT_INVALID_OFFSET; break; }
            if (write->val_len != 4) { error = WICED_BT_GATT_INVALID_ATTR_LEN; break; }
            if (!write->p_val || write->p_val[0] != MOTION_VERSION ||
                write->p_val[1] != MOTION_EVENT_DISPENSE_READY)
            { error = WICED_BT_GATT_VALUE_NOT_ALLOWED; break; }
            /* Nonblocking hand-off; a full sensor queue tells the main board
             * to retry instead of stalling the Bluetooth stack. */
            if (!vcnl4040_putt_ended()) { error = WICED_BT_GATT_INSUF_RESOURCE; break; }
            task_print_info("BLE: putt ended (event %u)",
                            (unsigned int)(write->p_val[2] | (write->p_val[3] << 8)));
            return wiced_bt_gatt_server_send_write_rsp(request->conn_id, request->opcode, handle);
        }
        if (handle != CCCD_HANDLE) { error = WICED_BT_GATT_WRITE_NOT_PERMIT; break; }
        if (request->conn_id != connection) { error = WICED_BT_GATT_INVALID_HANDLE; break; }
        if (write->offset) { error = WICED_BT_GATT_INVALID_OFFSET; break; }
        if (write->val_len != 2) { error = WICED_BT_GATT_INVALID_ATTR_LEN; break; }
        if (!write->p_val || write->p_val[1] != 0 || write->p_val[0] > 1)
        { error = WICED_BT_GATT_VALUE_NOT_ALLOWED; break; }
        memcpy(app_custom_service_custom_characteristic_client_char_config, write->p_val, 2);
        taskENTER_CRITICAL();
        subscribed = write->p_val[0] == 1;
        ++session; /* queued events never cross subscription boundaries */
        taskEXIT_CRITICAL();
        task_print_info("BLE: notifications %s", subscribed ? "enabled" : "disabled");
        return wiced_bt_gatt_server_send_write_rsp(request->conn_id, request->opcode, handle);
    }
    case GATT_HANDLE_VALUE_NOTIF:
    case GATT_HANDLE_VALUE_CONF:
        return WICED_BT_GATT_SUCCESS;
    case GATT_CMD_WRITE:
    case GATT_CMD_SIGNED_WRITE:
        return WICED_BT_GATT_WRITE_NOT_PERMIT; /* Commands have no ATT response. */
    default:
        break;
    }
    return wiced_bt_gatt_server_send_error_rsp(request->conn_id, request->opcode, handle, error);
}

static wiced_bt_gatt_status_t gatt_callback(wiced_bt_gatt_evt_t event, wiced_bt_gatt_event_data_t *data)
{
    switch (event)
    {
    case GATT_CONNECTION_STATUS_EVT:
        taskENTER_CRITICAL();
        connection = data->connection_status.connected ? data->connection_status.conn_id : 0;
        subscribed = false;
        congested = false;
        ++session;
        taskEXIT_CRITICAL();
        memset(app_custom_service_custom_characteristic_client_char_config, 0, 2);
        task_print_info("BLE: %s id=%u reason=0x%x", connection ? "connected" : "disconnected",
                        data->connection_status.conn_id, data->connection_status.reason);
        if (!connection) start_advertising();
        return WICED_BT_GATT_SUCCESS;
    case GATT_ATTRIBUTE_REQUEST_EVT:
        return attribute_request(&data->attribute_request);
    case GATT_CONGESTION_EVT:
        if (data->congestion.conn_id == connection)
        {
            taskENTER_CRITICAL();
            congested = data->congestion.congested;
            taskEXIT_CRITICAL();
        }
        return WICED_BT_GATT_SUCCESS;
    case GATT_GET_RESPONSE_BUFFER_EVT:
        data->buffer_request.buffer.p_app_rsp_buffer = pvPortMalloc(data->buffer_request.len_requested);
        data->buffer_request.buffer.p_app_ctxt = data->buffer_request.buffer.p_app_rsp_buffer;
        return data->buffer_request.buffer.p_app_rsp_buffer ? WICED_BT_GATT_SUCCESS : WICED_BT_GATT_INSUF_RESOURCE;
    case GATT_APP_BUFFER_TRANSMITTED_EVT:
        vPortFree(data->buffer_xmitted.p_app_ctxt);
        return WICED_BT_GATT_SUCCESS;
    default:
        return WICED_BT_GATT_SUCCESS;
    }
}

static wiced_result_t management_callback(wiced_bt_management_evt_t event, wiced_bt_management_evt_data_t *data)
{
    switch (event)
    {
    case BTM_ENABLED_EVT:
    {
        wiced_bt_gatt_status_t gatt_result;
        wiced_result_t result = data->enabled.status;
        task_print_info("BLE: asynchronous enable result=0x%lx", (unsigned long)result);
        if (result != WICED_BT_SUCCESS) { startup_failed("enable", result); return result; }
        wiced_bt_set_pairable_mode(WICED_FALSE, WICED_FALSE);
        gatt_result = wiced_bt_gatt_register(gatt_callback);
        if (gatt_result != WICED_BT_GATT_SUCCESS)
        {
            startup_failed("GATT register", gatt_result);
            return WICED_BT_ERROR;
        }
        gatt_result = wiced_bt_gatt_db_init(gatt_database, gatt_database_len, NULL);
        task_print_info("BLE: generated GATT init result=0x%x", gatt_result);
        if (gatt_result != WICED_BT_GATT_SUCCESS) { startup_failed("GATT database", gatt_result); return WICED_BT_ERROR; }
        result = wiced_bt_ble_set_raw_advertisement_data(CY_BT_ADV_PACKET_ELEM_COUNT, cy_bt_adv_packet_data);
        if (result != WICED_BT_SUCCESS)
        {
            startup_failed("advertisement data", result);
            return result;
        }
#ifdef CY_BT_SCAN_RSP_PACKET_ELEM_COUNT
#if CY_BT_SCAN_RSP_PACKET_ELEM_COUNT > 0
        result = wiced_bt_ble_set_raw_scan_response_data(CY_BT_SCAN_RSP_PACKET_ELEM_COUNT, cy_bt_scan_rsp_packet_data);
        if (result != WICED_BT_SUCCESS)
        {
            startup_failed("scan response data", result);
            return result;
        }
#endif
#else
        /* No generated scan response: leave the controller's startup default
         * empty. btstack 5.0.6 rejects (0, NULL) with 0x1FA6. */
        task_print_info("BLE: no configured scan response");
#endif
        task_print_info("BLE: generated advertising data result=0x%lx", (unsigned long)result);
        stack_state = BLE_READY;
        start_advertising();
        return result;
    }
    case BTM_BLE_ADVERT_STATE_CHANGED_EVT:
        advertising = data->ble_advert_state_changed;
        task_print_info("BLE: advertising state=%u", (unsigned int)advertising);
        break;
    case BTM_DISABLED_EVT:
        taskENTER_CRITICAL();
        stack_state = BLE_DISABLED;
        connection = 0;
        subscribed = false;
        advertising = BTM_BLE_ADVERT_OFF;
        ++session;
        taskEXIT_CRITICAL();
        task_print_warning("BLE: stack disabled");
        break;
    case BTM_SECURITY_REQUEST_EVT:
        return WICED_BT_NOT_AUTHORIZED;
    default:
        break;
    }
    return WICED_BT_SUCCESS;
}

static void ble_task(void *unused)
{
    (void)unused;
    task_print_info("BLE: platform init BLESS IPC / CM0P_BLESS");
    cybt_platform_config_init(&cybsp_bt_platform_cfg);
    stack_state = BLE_ENABLING;
    wiced_result_t result = wiced_bt_stack_init(management_callback, &wiced_bt_cfg_settings);
    task_print_info("BLE: stack init result=0x%lx", (unsigned long)result);
    if (result != WICED_BT_SUCCESS) startup_failed("stack init", result);
    for (;;)
    {
        bool dispatch = false;
        taskENTER_CRITICAL();
        if (stack_state == BLE_READY && !pump_pending &&
            (uxQueueMessagesWaiting(motion_queue) || (!connection && advertising == BTM_BLE_ADVERT_OFF)))
        {
            pump_pending = true;
            dispatch = true;
        }
        taskEXIT_CRITICAL();
        if (dispatch && wiced_bt_app_serialize_function(motion_pump, NULL) != WICED_BT_SUCCESS)
        {
            taskENTER_CRITICAL();
            pump_pending = false;
            taskEXIT_CRITICAL();
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static BaseType_t cli_status(char *buffer, size_t size, const char *command)
{
    static const char *const names[] = {"starting", "enabling", "ready", "failed", "disabled"};
    (void)command;
    taskENTER_CRITICAL();
    ble_state_t state = stack_state;
    uint16_t conn = connection, seq = sequence;
    bool sub = subscribed, busy = congested;
    unsigned int adv = advertising;
    uint32_t accepted = sent, lost = dropped;
    const char *failed_at = failure_stage;
    uint32_t code = failure_code;
    taskEXIT_CRITICAL();
    task_print_info("BLE: stack=%s advertising=%u (0=off)", names[state], adv);
    task_print_info("BLE: connection=%u subscribed=%u congested=%u", conn, sub, busy);
    task_print_info("BLE: sequence=%u accepted=%lu dropped=%lu", seq, (unsigned long)accepted, (unsigned long)lost);
    if (state == BLE_FAILED)
        task_print_error("BLE: failure=%s code=0x%lx", failed_at, (unsigned long)code);
    snprintf(buffer, size, "Status queued to console\r\n");
    return pdFALSE;
}

static BaseType_t cli_test(char *buffer, size_t size, const char *command)
{
    (void)command;
    bool queued = ble_motion_submit();
    const char *reason;
    taskENTER_CRITICAL();
    reason = stack_state != BLE_READY ? "stack not ready" : !connection ? "no connection" :
             !subscribed ? "notifications not subscribed" : "queue full";
    taskEXIT_CRITICAL();
    if (queued) snprintf(buffer, size, "Motion queued; see async notify result (0=accepted)\r\n");
    else snprintf(buffer, size, "Motion dropped: %s\r\n", reason);
    return pdFALSE;
}

void ble_motion_init(void)
{
    static const CLI_Command_Definition_t status_command = {"ble_status", "\r\nble_status\r\n", cli_status, 0};
    static const CLI_Command_Definition_t test_command = {"ble_motion_test", "\r\nble_motion_test\r\n", cli_test, 0};
    FreeRTOS_CLIRegisterCommand(&status_command);
    FreeRTOS_CLIRegisterCommand(&test_command);
    motion_queue = xQueueCreate(MOTION_QUEUE_DEPTH, sizeof(motion_event_t));
    if (!motion_queue || xTaskCreate(ble_task, "BLE motion", 1024, NULL, 2, NULL) != pdPASS)
    {
        startup_failed("queue/task allocation", WICED_BT_NO_RESOURCES);
    }
}
