-- ============================================================
--  Supabase Setup — Animal Detection System v1
--  Run in: Supabase → SQL Editor → New Query
--  Safe to re-run (IF NOT EXISTS everywhere)
-- ============================================================


-- ── 1. sensor_readings ──────────────────────────────────────
--  Stores periodic status from ESP32.
--  motion_detected: true when PIR triggered
--  detection_count: running count of motion events
--  rssi: WiFi signal strength
-- ─────────────────────────────────────────────────────────────
CREATE TABLE IF NOT EXISTS sensor_readings (
  id               BIGSERIAL PRIMARY KEY,
  created_at       TIMESTAMPTZ DEFAULT NOW() NOT NULL,
  motion_detected  BOOLEAN NOT NULL DEFAULT false,
  detection_count  INTEGER NOT NULL DEFAULT 0,
  rssi             SMALLINT
);

CREATE INDEX IF NOT EXISTS idx_readings_created_at
  ON sensor_readings (created_at DESC);

CREATE INDEX IF NOT EXISTS idx_readings_motion
  ON sensor_readings (motion_detected, created_at DESC)
  WHERE motion_detected = true;


-- ── 2. camera_images ────────────────────────────────────────
--  Stores JPEG images as base64 strings.
--  confirmed: false = pending user review, true = accepted
--  trigger: 'alert' (PIR) or 'manual' (website button)
-- ─────────────────────────────────────────────────────────────
CREATE TABLE IF NOT EXISTS camera_images (
  id          BIGSERIAL PRIMARY KEY,
  created_at  TIMESTAMPTZ DEFAULT NOW() NOT NULL,
  reading_id  BIGINT REFERENCES sensor_readings(id) ON DELETE SET NULL,
  trigger     TEXT NOT NULL DEFAULT 'alert'
              CHECK (trigger IN ('alert','manual')),
  image_data  TEXT NOT NULL,                  -- base64 JPEG with data: prefix
  confirmed   BOOLEAN NOT NULL DEFAULT false
);

CREATE INDEX IF NOT EXISTS idx_images_created_at
  ON camera_images (created_at DESC);
CREATE INDEX IF NOT EXISTS idx_images_unconfirmed
  ON camera_images (confirmed, created_at DESC)
  WHERE confirmed = false;


-- ── 3. capture_requests ─────────────────────────────────────
--  Coordination table between ESP32 and ESP-CAM.
--  ESP32 writes 'pending' rows → ESP-CAM polls → captures → marks done.
--  Website can also write 'manual' rows for on-demand captures.
--  status: 'pending' | 'processing' | 'done' | 'failed'
-- ─────────────────────────────────────────────────────────────
CREATE TABLE IF NOT EXISTS capture_requests (
  id          BIGSERIAL PRIMARY KEY,
  created_at  TIMESTAMPTZ DEFAULT NOW() NOT NULL,
  trigger     TEXT NOT NULL DEFAULT 'alert'
              CHECK (trigger IN ('alert','manual')),
  reading_id  BIGINT REFERENCES sensor_readings(id) ON DELETE SET NULL,
  status      TEXT NOT NULL DEFAULT 'pending'
              CHECK (status IN ('pending','processing','done','failed')),
  image_id    BIGINT REFERENCES camera_images(id) ON DELETE SET NULL,
  error_msg   TEXT
);

-- ESP-CAM only fetches pending rows — index makes this fast
CREATE INDEX IF NOT EXISTS idx_cap_req_pending
  ON capture_requests (created_at ASC)
  WHERE status = 'pending';


-- ── 4. Row Level Security (RLS) ──────────────────────────────
--  anon key gets full insert/select/update access.
--  No auth required — devices use anon key directly.
-- ─────────────────────────────────────────────────────────────
ALTER TABLE sensor_readings  ENABLE ROW LEVEL SECURITY;
ALTER TABLE camera_images    ENABLE ROW LEVEL SECURITY;
ALTER TABLE capture_requests ENABLE ROW LEVEL SECURITY;

-- Drop old policies cleanly before recreating
DO $$ BEGIN
  DROP POLICY IF EXISTS "anon_insert_readings"   ON sensor_readings;
  DROP POLICY IF EXISTS "anon_select_readings"   ON sensor_readings;
  DROP POLICY IF EXISTS "anon_insert_images"     ON camera_images;
  DROP POLICY IF EXISTS "anon_select_images"     ON camera_images;
  DROP POLICY IF EXISTS "anon_update_images"     ON camera_images;
  DROP POLICY IF EXISTS "anon_insert_requests"   ON capture_requests;
  DROP POLICY IF EXISTS "anon_select_requests"   ON capture_requests;
  DROP POLICY IF EXISTS "anon_update_requests"   ON capture_requests;
END $$;

-- sensor_readings
CREATE POLICY "anon_insert_readings" ON sensor_readings
  FOR INSERT TO anon WITH CHECK (true);
CREATE POLICY "anon_select_readings" ON sensor_readings
  FOR SELECT TO anon USING (true);

-- camera_images
CREATE POLICY "anon_insert_images" ON camera_images
  FOR INSERT TO anon WITH CHECK (true);
CREATE POLICY "anon_select_images" ON camera_images
  FOR SELECT TO anon USING (true);
CREATE POLICY "anon_update_images" ON camera_images
  FOR UPDATE TO anon USING (true) WITH CHECK (true);

-- capture_requests
CREATE POLICY "anon_insert_requests" ON capture_requests
  FOR INSERT TO anon WITH CHECK (true);
CREATE POLICY "anon_select_requests" ON capture_requests
  FOR SELECT TO anon USING (true);
CREATE POLICY "anon_update_requests" ON capture_requests
  FOR UPDATE TO anon USING (true) WITH CHECK (true);


-- ── 5. Useful Views ──────────────────────────────────────────

-- Latest ESP32 status (website header)
CREATE OR REPLACE VIEW latest_reading AS
  SELECT * FROM sensor_readings
  ORDER BY created_at DESC LIMIT 1;

-- All unconfirmed images (website popup queue)
CREATE OR REPLACE VIEW pending_images AS
  SELECT
    i.id,
    i.created_at,
    i.trigger,
    i.image_data,
    i.reading_id,
    r.motion_detected,
    r.detection_count
  FROM camera_images i
  LEFT JOIN sensor_readings r ON r.id = i.reading_id
  WHERE i.confirmed = false
  ORDER BY i.created_at DESC;

-- Full image gallery with context
CREATE OR REPLACE VIEW images_with_context AS
  SELECT
    i.id,
    i.created_at,
    i.trigger,
    i.confirmed,
    i.reading_id,
    r.motion_detected,
    r.detection_count,
    r.rssi
  FROM camera_images i
  LEFT JOIN sensor_readings r ON r.id = i.reading_id
  ORDER BY i.created_at DESC;

-- Detection events summary (for stats)
CREATE OR REPLACE VIEW detection_events AS
  SELECT
    r.id,
    r.created_at,
    r.detection_count,
    r.rssi,
    COUNT(i.id) AS photos_taken
  FROM sensor_readings r
  LEFT JOIN camera_images i ON i.reading_id = r.id
  WHERE r.motion_detected = true
  GROUP BY r.id
  ORDER BY r.created_at DESC;


-- ── 6. Auto-expire stale pending requests ────────────────────
--  If ESP-CAM is offline, pending requests pile up.
--  This marks any request older than 5 minutes as failed.
--  Uncomment the cron block if you have the pg_cron extension.
--
-- SELECT cron.schedule(
--   'expire-old-requests',
--   '* * * * *',
--   $$
--     UPDATE capture_requests
--     SET    status = 'failed',
--            error_msg = 'Auto-expired — CAM offline or unreachable'
--     WHERE  status IN ('pending', 'processing')
--       AND  created_at < NOW() - INTERVAL '5 minutes';
--   $$
-- );


-- ── 7. Verify setup ──────────────────────────────────────────
SELECT
  table_name,
  (
    SELECT COUNT(*) FROM information_schema.columns c
    WHERE c.table_name = t.table_name
      AND c.table_schema = 'public'
  ) AS column_count
FROM information_schema.tables t
WHERE table_schema = 'public'
  AND table_name IN ('sensor_readings', 'camera_images', 'capture_requests')
ORDER BY table_name;
