
<?php
// EE 470 - Smart Pet Feeding Insert API

header("Content-Type: application/json");
header("Cache-Control: no-store");

function respond($status, $body) {
    http_response_code($status);
    echo json_encode($body);
    exit;
}

if ($_SERVER["REQUEST_METHOD"] !== "POST") {
    header("Allow: POST");
    respond(405, ["error" => "POST required"]);
}

$configPath = dirname(__DIR__, 2)
    . "/private/feeding_config.php";

if (!is_file($configPath)) {
    respond(500, ["error" => "Server configuration missing"]);
}

$config = require $configPath;

$expectedKey = $config["api_key"] ?? "";
$providedKey = $_SERVER["HTTP_X_API_KEY"] ?? "";

if (
    !is_string($expectedKey) ||
    $expectedKey === "" ||
    !hash_equals($expectedKey, $providedKey)
) {
    respond(401, ["error" => "Unauthorized"]);
}

if ((int)($_SERVER["CONTENT_LENGTH"] ?? 0) > 4096) {
    respond(413, ["error" => "Request too large"]);
}

$data = json_decode(file_get_contents("php://input"), true);

if (!is_array($data)) {
    respond(400, ["error" => "Invalid JSON"]);
}

$duration = $data["duration_s"] ?? null;
$grams = $data["ATE_g"] ?? null;
$code = $data["code"] ?? null;
$token = $data["event_token"] ?? null;

if (
    !is_int($duration) ||
    !is_int($code) ||
    !is_numeric($grams) ||
    !is_scalar($grams) ||
    !is_finite((float)$grams) ||
    !is_string($token) ||
    !preg_match('/^[a-f0-9]{32}$/D', $token)
) {
    respond(400, ["error" => "Invalid event fields"]);
}

$grams = (float)$grams;

if (
    $grams < 0 ||
    $grams > 5000 ||
    !(
        ($code === 1 && $duration >= 1 && $duration <= 86400 && $grams > 0) ||
        ($code === -1 && $duration === -1)
    )
) {
    respond(400, ["error" => "Invalid feeding event"]);
}

try {
    mysqli_report(MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT);

    $conn = new mysqli(
        $config["db_host"],
        $config["db_user"],
        $config["db_password"],
        $config["db_name"]
    );

    $conn->set_charset("utf8mb4");
        // California time (PST = UTC-8, PDT = UTC-7)
    date_default_timezone_set("America/Los_Angeles");
    
    $offset = (new DateTimeImmutable("now"))
        ->format("P");
    
    $conn->query("SET time_zone = '" . $offset . "'");

    // Reject conflicting uses of the same event token.
    $stmt = $conn->prepare(
        "INSERT INTO FeedingEvents
            (duration_s, ATE_g, code, event_token)
         VALUES (?, ?, ?, ?)
         ON DUPLICATE KEY UPDATE
            event_id = LAST_INSERT_ID(event_id)"
    );

    $stmt->bind_param(
        "idis",
        $duration,
        $grams,
        $code,
        $token
    );

    $stmt->execute();

    $inserted = $stmt->affected_rows === 1;
    $id = $conn->insert_id;
    $stmt->close();

    $check = $conn->prepare(
        "SELECT duration_s, ATE_g, code
         FROM FeedingEvents
         WHERE event_id = ?"
    );
    $check->bind_param("i", $id);
    $check->execute();
    $stored = $check->get_result()->fetch_assoc();
    $check->close();
    $conn->close();

    if (
        !$stored ||
        (int)$stored["duration_s"] !== $duration ||
        (int)$stored["code"] !== $code ||
        abs((float)$stored["ATE_g"] - round($grams, 2)) > 0.005
    ) {
        respond(409, ["error" => "Event token conflict"]);
    }

    respond($inserted ? 201 : 200, [
        "status" => "success",
        "duplicate" => !$inserted,
        "id" => $id
    ]);

} catch (mysqli_sql_exception $e) {
    error_log($e->getMessage());
    respond(500, ["error" => "Database operation failed"]);
}
