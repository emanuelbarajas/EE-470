
<?php
// ======================================================
// EE 470 - Smart Pet Feeding Monitor
// Part 3 - Gemini AI Feeding Analysis
// Version 3.0 - Gemini 3.5 Flash Lite
// ======================================================

header("Content-Type: application/json; charset=utf-8");
header("Cache-Control: no-store");
header("X-Content-Type-Options: nosniff");

function respond(int $status, array $data): void {
    http_response_code($status);
    echo json_encode($data, JSON_UNESCAPED_SLASHES);
    exit;
}

// ------------------------------------------------------
// Accept POST requests only
// ------------------------------------------------------

if ($_SERVER["REQUEST_METHOD"] !== "POST") {
    header("Allow: POST");
    respond(405, [
        "status" => "error",
        "error" => "POST required"
    ]);
}

// ------------------------------------------------------
// Load private configuration
// ------------------------------------------------------

$configPath = dirname(__DIR__, 2)
    . "/private/feeding_config.php";

if (!is_file($configPath)) {
    respond(500, [
        "status" => "error",
        "error" => "Server configuration missing"
    ]);
}

$config = require $configPath;

$apiKey = $config["gemini_api_key"] ?? "";
$model = "gemini-3.5-flash-lite";

if (!is_string($apiKey) || trim($apiKey) === "") {
    respond(503, [
        "status" => "error",
        "error" => "Gemini API key is not configured"
    ]);
}

// ------------------------------------------------------
// Retrieve last 20 valid ATE events
// ------------------------------------------------------

try {
    mysqli_report(
        MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT
    );

    $db = new mysqli(
        $config["db_host"],
        $config["db_user"],
        $config["db_password"],
        $config["db_name"]
    );

    $db->set_charset("utf8mb4");

    $stmt = $db->prepare("
        SELECT
            event_id,
            timestamp,
            duration_s,
            ATE_g
        FROM FeedingEvents
        WHERE code = 1
          AND duration_s > 0
          AND ATE_g > 0
        ORDER BY timestamp DESC, event_id DESC
        LIMIT 20
    ");

    $stmt->execute();
    $result = $stmt->get_result();

    $events = [];

    while ($row = $result->fetch_assoc()) {
        $duration = (int)$row["duration_s"];
        $grams = (float)$row["ATE_g"];

        $events[] = [
            "event_id" => (int)$row["event_id"],
            "timestamp" => $row["timestamp"],
            "duration_s" => $duration,
            "ATE_g" => $grams,
            "speed_g_sec" => round(
                $grams / $duration, 4
            )
        ];
    }

    $stmt->close();
    $db->close();

} catch (Throwable $e) {
    error_log(
        "[FEEDING AI] Database error: " . $e->getMessage()
    );

    respond(500, [
        "status" => "error",
        "error" => "Unable to retrieve feeding records"
    ]);
}

// ------------------------------------------------------
// Require at least two feeding events
// ------------------------------------------------------

if (count($events) < 2) {
    respond(200, [
        "status" => "insufficient_data",
        "message" =>
            "At least two valid feeding events are needed for comparison.",
        "feeding_records" => count($events)
    ]);
}

// ------------------------------------------------------
// Calculate historical averages
// Exclude latest event from historical baseline
// ------------------------------------------------------

$latest = $events[0];
$previous = array_slice($events, 1);

$count = count($previous);

$totalDuration = 0.0;
$totalGrams = 0.0;
$totalSpeed = 0.0;

foreach ($previous as $event) {
    $totalDuration += $event["duration_s"];
    $totalGrams += $event["ATE_g"];
    $totalSpeed += $event["speed_g_sec"];
}

$averages = [
    "duration_s" => round(
        $totalDuration / $count, 2
    ),
    "ATE_g" => round(
        $totalGrams / $count, 2
    ),
    "speed_g_sec" => round(
        $totalSpeed / $count, 4
    )
];

// ------------------------------------------------------
// System instructions for Gemini
// ------------------------------------------------------

$systemInstruction = <<<TEXT
You are analyzing pet feeding measurements for an
educational IoT Smart Pet Feeding dashboard.

Compare the latest feeding event with the historical
averages calculated from previous feeding events.

Analyze these measurements:
1. Eating duration in seconds.
2. Food consumed in grams.
3. Eating speed in grams per second.
4. Unusual changes or feeding trends.

Use only the provided measurements.
Do not invent information or measurements.
Do not diagnose medical conditions.
Do not claim that one unusual event proves illness.

If the historical sample is small, explain that
the comparison is preliminary.

Classify the latest event as NORMAL or UNUSUAL
relative to the available historical measurements.

Return a JSON object containing exactly:
{
  "status": "NORMAL or UNUSUAL",
  "analysis": "A short, clear explanation."
}

Do not include Markdown code fences.
TEXT;

// ------------------------------------------------------
// Build Gemini input
// ------------------------------------------------------

$input = [
    "latest_event" => $latest,
    "previous_averages" => $averages,
    "previous_event_count" => $count,
    "feeding_history_newest_first" => $events
];

$prompt =
    "Analyze the following pet feeding records:\n"
    . json_encode(
        $input,
        JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES
    )
    . "\n\nCompare the latest event against the"
    . " previous-event averages."
    . "\nDiscuss duration, grams consumed, eating speed,"
    . " and any unusual trends."
    . "\nKeep the response concise.";

// ------------------------------------------------------
// Gemini REST API
// ------------------------------------------------------

$endpoint =
    "https://generativelanguage.googleapis.com/v1beta/models/"
    . $model
    . ":generateContent";

$payload = [
    "systemInstruction" => [
        "parts" => [
            ["text" => $systemInstruction]
        ]
    ],
    "contents" => [
        [
            "role" => "user",
            "parts" => [
                ["text" => $prompt]
            ]
        ]
    ],
    "generationConfig" => [
        "temperature" => 0.2,
        "maxOutputTokens" => 2048,
        "responseMimeType" => "application/json"
    ]
];

// ------------------------------------------------------
// Gemini request with retry handling
// ------------------------------------------------------

$maxAttempts = 3;
$response = false;
$httpCode = 0;
$curlError = "";

for ($attempt = 1; $attempt <= $maxAttempts; $attempt++) {

    $ch = curl_init($endpoint);

    if ($ch === false) {
        respond(503, [
            "status" => "error",
            "error" => "Unable to initialize Gemini request"
        ]);
    }

    curl_setopt_array($ch, [
        CURLOPT_POST => true,
        CURLOPT_RETURNTRANSFER => true,
        CURLOPT_HTTPHEADER => [
            "Content-Type: application/json",
            "x-goog-api-key: " . $apiKey
        ],
        CURLOPT_POSTFIELDS => json_encode($payload),
        CURLOPT_CONNECTTIMEOUT => 8,
        CURLOPT_TIMEOUT => 20
    ]);

    $response = curl_exec($ch);

    $httpCode = curl_getinfo(
        $ch,
        CURLINFO_HTTP_CODE
    );

    $curlError = curl_error($ch);

    curl_close($ch);

    if ($response !== false && $httpCode === 200) {
        break;
    }

    error_log(
        "[FEEDING AI] Attempt {$attempt}: HTTP {$httpCode}"
        . " | cURL: {$curlError}"
        . " | Response: "
        . substr((string)$response, 0, 1000)
    );

    // Retry only temporary failures
    $retryable =
        $response === false ||
        in_array($httpCode, [429, 500, 502, 503, 504], true);

    if (!$retryable || $attempt === $maxAttempts) {
        break;
    }

    // Short exponential backoff
    sleep($attempt);
}

// ------------------------------------------------------
// Handle failed Gemini request
// ------------------------------------------------------

if ($response === false || $httpCode !== 200) {

    respond(503, [
        "status" => "error",
        "error" =>
            "Gemini analysis is temporarily unavailable.",
        "gemini_http_status" => $httpCode
    ]);
}

// ------------------------------------------------------
// Decode Gemini response
// ------------------------------------------------------

$geminiResponse = json_decode($response, true);

if (!is_array($geminiResponse)) {
    error_log("[FEEDING AI] Invalid Gemini API JSON.");

    respond(503, [
        "status" => "error",
        "error" => "Invalid Gemini API response"
    ]);
}

// ------------------------------------------------------
// Extract Gemini-generated text
// ------------------------------------------------------

$text = "";

$parts =
    $geminiResponse["candidates"][0]["content"]["parts"]
    ?? [];

foreach ($parts as $part) {
    if (isset($part["text"]) && is_string($part["text"])) {
        $text .= $part["text"];
    }
}

if (trim($text) === "") {
    $finishReason =
        $geminiResponse["candidates"][0]["finishReason"]
        ?? "UNKNOWN";

    error_log(
        "[FEEDING AI] Empty Gemini output. Finish: "
        . $finishReason
    );

    respond(503, [
        "status" => "error",
        "error" => "Gemini returned an empty response",
        "finish_reason" => $finishReason
    ]);
}

// ------------------------------------------------------
// Decode generated JSON
// ------------------------------------------------------

$analysis = json_decode($text, true);

if (!is_array($analysis)) {
    error_log(
        "[FEEDING AI] Generated JSON parsing failed: "
        . substr($text, 0, 1000)
    );

    respond(503, [
        "status" => "error",
        "error" => "Gemini response parsing failed"
    ]);
}

// ------------------------------------------------------
// Validate Gemini analysis
// ------------------------------------------------------

$assessment = $analysis["status"] ?? null;
$explanation = $analysis["analysis"] ?? null;

if (
    !in_array($assessment, ["NORMAL", "UNUSUAL"], true) ||
    !is_string($explanation) ||
    trim($explanation) === ""
) {
    respond(503, [
        "status" => "error",
        "error" => "Gemini returned incomplete analysis"
    ]);
}

// ------------------------------------------------------
// Return successful analysis to dashboard
// ------------------------------------------------------

respond(200, [
    "status" => "success",
    "model" => $model,
    "feeding_records" => count($events),
    "latest" => $latest,
    "averages" => $averages,
    "assessment" => $assessment,
    "analysis" => trim($explanation)
]);
