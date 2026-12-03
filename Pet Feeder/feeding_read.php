
<?php
// ==================================================
// EE 470 - Smart Pet Feeding Monitor
// Part 2 - Feeding Data Read API
// ==================================================

header("Content-Type: application/json; charset=utf-8");
header("Cache-Control: no-store");
header("Access-Control-Allow-Origin: https://emanuelbarajas.com");

// --------------------------------------------------
// JSON Response Helper
// --------------------------------------------------

function respond($status, $data) {
    http_response_code($status);
    echo json_encode($data);
    exit;
}

// --------------------------------------------------
// Only Allow GET Requests
// --------------------------------------------------

if ($_SERVER["REQUEST_METHOD"] !== "GET") {
    header("Allow: GET");
    respond(405, [
        "status" => "error",
        "message" => "GET required"
    ]);
}

// --------------------------------------------------
// Load Private Database Configuration
// --------------------------------------------------

$configPath = dirname(__DIR__, 2)
    . "/private/feeding_config.php";

if (!is_file($configPath)) {
    respond(500, [
        "status" => "error",
        "message" => "Server configuration missing"
    ]);
}

$config = require $configPath;

// --------------------------------------------------
// Connect to MariaDB
// --------------------------------------------------

try {

    mysqli_report(
        MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT
    );

    $conn = new mysqli(
        $config["db_host"],
        $config["db_user"],
        $config["db_password"],
        $config["db_name"]
    );

    $conn->set_charset("utf8mb4");

    // --------------------------------------------------
    // Set California Timezone
    // --------------------------------------------------

    date_default_timezone_set("America/Los_Angeles");

    $offset = (new DateTimeImmutable("now"))
        ->format("P");

    $conn->query(
        "SET time_zone = '" . $offset . "'"
    );

    // --------------------------------------------------
    // Retrieve Feeding Records
    // --------------------------------------------------

    $sql = "
        SELECT
            event_id,
            timestamp,
            duration_s,
            ATE_g,
            code
        FROM FeedingEvents
        ORDER BY timestamp DESC, event_id DESC
        LIMIT 1000
    ";

    $result = $conn->query($sql);

    $events = [];

    while ($row = $result->fetch_assoc()) {

        $events[] = [
            "event_id" => (int)$row["event_id"],
            "timestamp" => $row["timestamp"],
            "duration_s" => (int)$row["duration_s"],
            "ATE_g" => (float)$row["ATE_g"],
            "code" => (int)$row["code"]
        ];
    }

    $result->free();
    $conn->close();

    // --------------------------------------------------
    // Return JSON
    // --------------------------------------------------

    respond(200, [
        "status" => "success",
        "timezone" => "America/Los_Angeles",
        "count" => count($events),
        "events" => $events
    ]);

} catch (mysqli_sql_exception $e) {

    error_log($e->getMessage());

    respond(500, [
        "status" => "error",
        "message" => "Database query failed"
    ]);
}
