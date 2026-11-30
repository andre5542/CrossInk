// Approves a pending Storyteller device link for `reader`, as the /device page does.
// Copy into applications/web, load .env.development, run: npx tsx approve_device.ts <USER-CODE> [deny]
import { approveDeviceAuthorization, denyDeviceAuthorization, getDeviceAuthorizationByUserCode } from "@/database/deviceAuthorizations"
import { getUserByUsernameOrEmail } from "@/database/users"
const [code, action] = process.argv.slice(2)
const auth = await getDeviceAuthorizationByUserCode(code ?? "")
const user = await getUserByUsernameOrEmail("reader")
if (!auth || !user) { console.log("no such code or user"); process.exit(1) }
if (action === "deny") await denyDeviceAuthorization(auth.id)
else await approveDeviceAuthorization(auth.id, user.id)
console.log(action === "deny" ? "denied" : "approved", code)
process.exit(0)
