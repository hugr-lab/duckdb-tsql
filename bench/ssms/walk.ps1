# In the desktop of the logged-in user: opens SSMS and expands Object Explorer node by node. Every step goes with its time to
# walk.log, so that a captured query can be laid to a node. Screenshots on the way.
param([string]$Server = 'localhost', [string]$Out = 'C:\bench\out', [int]$Deepest = 9, [int]$Most = 900, [switch]$Look, [string]$Linked = '', [switch]$Short)
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes, UIAutomationClientsideProviders, System.Windows.Forms, System.Drawing
# The tree is a SysTreeView32, which UI Automation shows as an empty pane: it is asked by its own messages. The text of a
# node comes back through memory in the process of SSMS.
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices; using System.Text;
public class TreeView {
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern IntPtr SendMessageW(IntPtr w, uint m, IntPtr a, IntPtr b);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr w, out uint id);
  [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint access, bool inherit, uint id);
  [DllImport("kernel32.dll")] static extern IntPtr VirtualAllocEx(IntPtr p, IntPtr at, IntPtr size, uint type, uint protect);
  [DllImport("kernel32.dll")] static extern bool WriteProcessMemory(IntPtr p, IntPtr at, byte[] data, IntPtr size, out IntPtr done);
  [DllImport("kernel32.dll")] static extern bool ReadProcessMemory(IntPtr p, IntPtr at, byte[] data, IntPtr size, out IntPtr done);
  const int Item = 64, Chars = 512;
  readonly IntPtr window, process, memory;
  public TreeView(IntPtr window) {
    this.window = window; uint id; GetWindowThreadProcessId(window, out id);
    process = OpenProcess(0x38, false, id); // VM_OPERATION | VM_READ | VM_WRITE
    memory = VirtualAllocEx(process, IntPtr.Zero, (IntPtr)(Item + Chars * 2), 0x3000, 4);
    if (memory == IntPtr.Zero) throw new Exception("no memory in the process of the tree");
  }
  IntPtr Next(int which, IntPtr node) { return SendMessageW(window, 0x110A, (IntPtr)which, node); }
  public IntPtr Root() { return Next(0, IntPtr.Zero); }
  public IntPtr Child(IntPtr node) { return Next(4, node); }
  public IntPtr Sibling(IntPtr node) { return Next(1, node); }
  public void Show(IntPtr node) { SendMessageW(window, 0x1114, IntPtr.Zero, node); }
  public void Expand(IntPtr node) { SendMessageW(window, 0x1102, (IntPtr)2, node); }
  // TVITEMW of a 64-bit process: mask 0, hItem 8, state 16, stateMask 20, pszText 24, cchTextMax 32, cChildren 44
  public string Text(IntPtr node, out bool children) {
    var data = new byte[Item + Chars * 2]; IntPtr done;
    BitConverter.GetBytes(0x41).CopyTo(data, 0); // TVIF_TEXT | TVIF_CHILDREN
    BitConverter.GetBytes(node.ToInt64()).CopyTo(data, 8);
    BitConverter.GetBytes(memory.ToInt64() + Item).CopyTo(data, 24);
    BitConverter.GetBytes(Chars).CopyTo(data, 32);
    WriteProcessMemory(process, memory, data, (IntPtr)data.Length, out done);
    SendMessageW(window, 0x113E, IntPtr.Zero, memory);
    ReadProcessMemory(process, memory, data, (IntPtr)data.Length, out done);
    children = BitConverter.ToInt32(data, 44) != 0;
    var text = Encoding.Unicode.GetString(data, Item, Chars * 2); return text.Substring(0, Math.Max(0, text.IndexOf('\0')));
  }
}
'@
$ssms = 'C:\Program Files\Microsoft SQL Server Management Studio 22\Release\Common7\IDE\SSMS.exe'
New-Item -ItemType Directory -Force $Out | Out-Null
function Log($text) { "$([DateTime]::UtcNow.ToString('o'))`t$text" | Add-Content "$Out\walk.log" -Encoding utf8 }
function Shot($name) {
  $b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
  $bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
  [System.Drawing.Graphics]::FromImage($bmp).CopyFromScreen(0, 0, 0, 0, $bmp.Size)
  $bmp.Save("$Out\$name.png"); $bmp.Dispose()
}
$UIA = [System.Windows.Automation.AutomationElement]
$Scope = [System.Windows.Automation.TreeScope]
function By($property, $value) { New-Object System.Windows.Automation.PropertyCondition $property, $value }
function Windows($id) { $UIA::RootElement.FindAll($Scope::Children, (By $UIA::ProcessIdProperty $id)) }
Log "start $Server"
if (-not (Get-Process SSMS -ErrorAction SilentlyContinue)) {
  Start-Process $ssms "-S $Server -C -nosplash"
}
# the first start asks for an account: skipped
for ($i = 0; $i -lt 45; $i++) {
  Start-Sleep 2
  $p = Get-Process SSMS -ErrorAction SilentlyContinue | Select-Object -First 1
  if (-not $p) { continue }
  $skip = Windows $p.Id | ForEach-Object { $_.FindFirst($Scope::Descendants, (By $UIA::AutomationIdProperty 'NotNowLink')) } | Select-Object -First 1
  if ($skip) {
    Shot 'account'; Log 'skip the account'
    $skip.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
    Start-Sleep 25; break
  }
  if ($p.MainWindowTitle -like 'SQLQuery*' -or ($p.MainWindowTitle -and $i -gt 12)) { break }
}
# then whether to connect: yes, when it is Windows Authentication (without -A and -U)
$ask = Windows $p.Id | ForEach-Object { $_.FindAll($Scope::Descendants, [System.Windows.Automation.Condition]::TrueCondition) } |
  Where-Object { $_.Current.Name -like 'Connect to the following server*' } | Select-Object -First 1
if ($ask) {
  Shot 'connect'; Log "asked: $($ask.Current.Name -replace '\s+', ' ')"
  if ($ask.Current.Name -notmatch 'Windows Authentication') { Log 'not Windows Authentication'; exit 1 }
  $yes = Windows $p.Id | ForEach-Object { $_.FindFirst($Scope::Descendants, (By $UIA::NameProperty 'Yes')) } | Select-Object -First 1
  $yes.SetFocus(); [System.Windows.Forms.SendKeys]::SendWait('{ENTER}')
  Start-Sleep 20
}
Shot 'opened'
foreach ($w in (Windows $p.Id)) {
  Log "window '$($w.Current.Name)' $($w.Current.ClassName)"
  foreach ($e in $w.FindAll($Scope::Descendants, [System.Windows.Automation.Condition]::TrueCondition)) {
    if ($e.Current.ControlType.ProgrammaticName -match 'Button|Tree|Window|Pane|Edit|Hyperlink') {
      Log "  $($e.Current.ControlType.ProgrammaticName) '$($e.Current.Name)' id=$($e.Current.AutomationId) $($e.Current.ClassName)"
    }
  }
}
if ($Look) { Log 'end'; exit }
$pane = Windows $p.Id | ForEach-Object { $_.FindAll($Scope::Descendants, [System.Windows.Automation.Condition]::TrueCondition) } |
  Where-Object { $_.Current.ClassName -like '*SysTreeView32*' } | Select-Object -First 1
if (-not $pane) { Log 'no tree'; exit 1 }
$tree = New-Object TreeView ([IntPtr]$pane.Current.NativeWindowHandle)
$script:count = 0
function Children($node) { for ($c = $tree.Child($node); $c -ne [IntPtr]::Zero; $c = $tree.Sibling($c)) { $c } }
function Walk($node, $path, $depth) {
  $more = $false
  $name = "$path/$($tree.Text($node, [ref]$more))"
  $script:last = $node
  if (-not $more) { Log "leaf $name"; return }
  if ($depth -gt $Deepest -or $script:count -ge $Most) { Log "left $name"; return }
  $script:count++
  Log "expand $name"
  $tree.Expand($node)
  $before = -1
  for ($i = 0; $i -lt 100; $i++) {
    Start-Sleep -Milliseconds 120
    $children = @(Children $node)
    if ($tree.Text($node, [ref]$more) -notmatch 'expanding' -and $children.Count -eq $before) { break }
    $before = $children.Count
  }
  Log "done $name $($children.Count)$(if ($i -eq 100) { ' (gave up waiting)' })"
  if ($depth -eq 1) { Shot "level1-$($script:count)" }
  # of the hundreds of system objects one of a folder is enough, and a system database is like any other
  $folder = ($name -split '/')[-1]
  $only = if ($Linked) { @('Server Objects', 'Linked Servers', $Linked)[$depth] } # the way to the linked server
  $opened = 0
  foreach ($child in $children) {
    $text = $tree.Text($child, [ref]$more)
    if ($only -and $text -ne $only) { continue }
    if ($Short -and $text -like 'System *') { Log "left $name/$text"; continue } # for a screenshot of the user's own objects
    if ($more -and ($folder -in 'System Databases', 'System Catalogs' -or ($folder -like 'System *' -and $opened -ge 1 -and $text -like '*.*'))) {
      Log "left $name/$text"; continue
    }
    if ($more) { $opened++ }
    Walk $child $name ($depth + 1)
  }
}
for ($root = $tree.Root(); $root -ne [IntPtr]::Zero; $root = $tree.Sibling($root)) { Walk $root '' 0 }
$tree.Show($script:last)
Start-Sleep 1
Shot 'end'
$tree.Show($tree.Root())
Start-Sleep 1
Shot 'walked'
Log 'end'
