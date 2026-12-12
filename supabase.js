import { createClient } from '@supabase/supabase-js';

export const BOARD_PUBLIC_COLUMNS = 'board_id,board_seen_at,board_interval_min,board_battery_v,board_battery_pct';

export async function checkBoardSchema(authClient) {
  const db = authClient();
  const signal = AbortSignal.timeout(5000);
  const [plants, ingest] = await Promise.all([
    db.from('plants').select(`${BOARD_PUBLIC_COLUMNS},board_key_hash,sensors,sensors_updated_at`, { head: true })
      .limit(0).abortSignal(signal),
    // Null credentials exercise the deployed RPC and its anon grant without matching or updating a plant.
    db.rpc('board_report', { p_board_id: null, p_board_key: null }).abortSignal(signal),
  ]);
  return !plants.error && !ingest.error && ingest.data === 'bad_request';
}

export function createSupabaseFactory(url, key, fetch = globalThis.fetch) {
  if (!url || !key) return null;

  return ({ token, storage } = {}) => createClient(url, key, {
    global: { fetch, ...(token && { headers: { Authorization: `Bearer ${token}` } }) },
    auth: {
      autoRefreshToken: false,
      persistSession: Boolean(storage),
      detectSessionInUrl: false,
      ...(storage && { flowType: 'pkce', storage }),
    },
  });
}

